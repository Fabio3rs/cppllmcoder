#include "agent.hpp"

#include "agent_driver.hpp"
#include "agents/agent_action.hpp"
#include "brain_store.hpp"
#include "done_task_signal.hpp"
#include "json_utils.hpp"
#include "llm_chat_streamer.hpp"
#include "time_utils.hpp"
#include "utils/utf8_text.hpp"
#include "uuid_utils.hpp"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <format>
#include <nlohmann/json.hpp>
#include <openai/openai.hpp>
#include <print>
#include <string_view>
#include <utility>

namespace {
constexpr int kMaxHistory = 512;

std::string build_params_json(const SessionInfo &s) {
    nlohmann::json j;
    j["model"] = s.model;

    if (!s.model_version.empty()) {
        j["model_version"] = s.model_version;
    }

    j["endpoint"] = s.endpoint;
    j["temperature"] = s.temperature;
    j["top_p"] = s.top_p;

    if (s.top_k > 0) {
        j["top_k"] = s.top_k;
    }

    if (s.max_tokens > 0) {
        j["max_tokens"] = s.max_tokens;
    }
    j["seed"] = s.seed;
    return j.dump();
}
} // namespace

Agent::Agent(const app::Options &opts, std::shared_ptr<ToolRegistry> tools,
             std::shared_ptr<IPromptManager> prompts,
             std::shared_ptr<IToolConsentProvider> consent,
             std::shared_ptr<IExecutionLogger> logger,
             std::shared_ptr<IStatsRecorder> stats,
             std::shared_ptr<DoneTaskSignal> done)
    : luaContext(opts.lua_metering), options(opts), tool_registry(std::move(tools)),
      prompt_manager(std::move(prompts)), consent_provider(std::move(consent)),
      execution_logger(std::move(logger)), stats_recorder(std::move(stats)),
      done_task_signal(std::move(done)) {
    session_info.id = options.session_id_override.empty()
                          ? utils::generate_uuid_v4()
                          : options.session_id_override;
    session_info.model = options.model;
    session_info.model_version = options.model_version;
    session_info.endpoint = options.endpoint;
    session_info.temperature = options.temperature;
    session_info.top_p = options.top_p;
    session_info.top_k = options.top_k;
    session_info.max_tokens = options.max_tokens;
    session_info.seed = options.seed;
    session_info.params_json = build_params_json(session_info);

    brain_store =
        std::make_unique<BrainStore>(BrainStore::open(options.db_path));
    brain_store->ensureSession(session_info);

    if (options.restore_history && brain_store) {
        try {
            session_info = brain_store->loadSession(session_info.id);
            history = brain_store->loadMessages(session_info.id, kMaxHistory);
            messages_cache.clear();
            total_tokens = brain_store->sessionTokenCount(session_info.id);
            for (const auto &msg : history) {
                append_to_cache(msg);
            }
            prune_context();
            if (stats_recorder && total_tokens > 0) {
                stats_recorder->incrementTokenCount(
                    static_cast<int>(total_tokens));
            }
        } catch (const std::exception &ex) {
            std::fprintf(stderr, "[agent] failed to restore session '%s': %s\n",
                         session_info.id.c_str(), ex.what());
        }
    }

    if (tool_registry) {
        auto toolInvocationHandler =
            [this](
                const ToolMetadata &meta, const ITool &tool,
                sol::variadic_args va,
                sol::this_state s) -> ToolResult {
            // Opcional: geramos uma prévia em JSON só para consent/log.
            auto preview = LuaContext::luaVariadicToJson(va, s).value_or(
                std::string{"<lua-args>"});
            ToolInvocationContext ctx{meta, std::move(preview), 0,
                                      std::chrono::milliseconds{0},
                                      session_info};
            if (brain_store && prompt_manager) {
                const auto prompt_text =
                    prompt_manager->buildToolDecisionPrompt(ctx);
                brain_store->insertPromptLog(
                    "", session_info.id, "tool_decision", session_info.model,
                    session_info.model_version, prompt_text, "", 0, 0,
                    std::chrono::milliseconds{0});
            }
            struct RestoreActivity {
                IAgentDriver *driver;
                ~RestoreActivity() {
                    if (driver)
                        driver->on_activity(AgentActivity::ExecutingLua);
                }
            } restore{executing_driver};
            if (executing_driver)
                executing_driver->on_activity(AgentActivity::WaitingForApproval,
                                              meta.name);
            const auto consent_start = std::chrono::steady_clock::now();
            auto decision = evaluate_tool_consent(ctx);
            const auto consent_end = std::chrono::steady_clock::now();
            const auto consent_latency =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    consent_end - consent_start);
            if (decision.action == ToolDecisionKind::Deny ||
                decision.action == ToolDecisionKind::AbortConversation) {
                return std::unexpected(
                    ToolFailure("denied by consent provider", "consent"));
            }
            // Se o provedor ajustou os argumentos, tentamos interpretá-los
            // como JSON e re-hidratar para Lua? Por ora, priorizamos
            // segurança e retornamos erro.
            if (decision.action == ToolDecisionKind::ModifyArgs) {
                return std::unexpected(
                    "argument modification not supported with lua args");
            }
            const auto start = std::chrono::steady_clock::now();
            if (executing_driver) {
                if (executing_driver->stop_requested())
                    return std::unexpected(
                        ToolFailure("turn cancelled", "cancelled"));
                executing_driver->on_activity(AgentActivity::ExecutingTool,
                                              meta.name);
            }
            auto result = tool.invoke(va, s);
            const auto end = std::chrono::steady_clock::now();
            const auto duration =
                std::chrono::duration_cast<std::chrono::milliseconds>(end -
                                                                      start);

            const bool success = result.has_value();
            std::string summary;
            if (success) {
                const sol::object &val = *result;
                switch (val.get_type()) {
                case sol::type::string:
                    summary = val.as<std::string>();
                    break;
                case sol::type::number:
                    summary = std::to_string(val.as<double>());
                    break;
                case sol::type::boolean:
                    summary = val.as<bool>() ? "true" : "false";
                    break;
                case sol::type::nil:
                    summary = "null";
                    break;
                default: {
                    auto json_summary = LuaContext::luaObjectToJson(val);
                    summary = json_summary.value_or("<unserializable result>");
                    break;
                }
                }
                if (summary.size() > 200) {
                    summary = std::string(utf8::prefix_by_bytes(summary, 200));
                }
            } else {
                summary = result.error().message;
            }

            if (brain_store) {
                brain_store->insertToolInvocation(
                    ctx, decision, duration, consent_latency, success, summary);
            }
            if (execution_logger) {
                execution_logger->logToolEvent(ctx, decision, duration, success,
                                               summary, session_info);
            }

            return result;
        };
        luaContext.bindTools(*tool_registry, toolInvocationHandler);
    }

    // Reconnect tools before decoding globals that refer to them.
    const auto previous = options.restore_history
                              ? brain_store->loadLuaSnapshot(session_info.id)
                              : std::nullopt;
    const auto restored = luaContext.enableSnapshots(
        [this](std::string_view state) {
            brain_store->saveLuaSnapshot(session_info.id, state);
        },
        previous);
    if (!restored)
        std::fprintf(stderr, "[agent] Lua snapshot unavailable: %s\n",
                     restored.error().c_str());
    if (options.restore_history && !history.empty()) {
        if (tool_registry && prompt_manager)
            refreshToolPrompt();
        if (previous && restored) {
            if (history.front().role == MessageRole::System)
                messages_cache.front()["content"].get_ref<std::string &>() +=
                    "\nLua globals restored from the latest saved checkpoint.";
        } else if (history.back().role != MessageRole::System ||
                   history.back().content != kLuaResetNotice) {
            // Reopening at the same conversation boundary is idempotent.
            const auto now = time_utils::to_iso8601_ms(time_utils::now_system());
            add_to_history(Message{.id = 0,
                                   .role = MessageRole::System,
                                   .content = std::string(kLuaResetNotice),
                                   .session_id = session_info.id,
                                   .created_at = now,
                                   .updated_at = now,
                                   .duration = std::chrono::milliseconds{0},
                                   .token_count = 0});
        }
    }
}

Agent::~Agent() = default;

void Agent::refreshToolPrompt() {
    if (!prompt_manager || history.empty() ||
        history.front().role != MessageRole::System)
        return;
    auto prompt = prompt_manager->buildSystemPrompt(*this);
    if (options.tool_mode == app::ToolMode::Tagged && history.front().id)
        prompt += std::format("\n<id>{}</id>\n",history.front().id);
    messages_cache.front()["content"] = std::move(prompt);
}

std::string Agent::run_step(std::string_view input, IAgentDriver &driver,
                            openai::OpenAI &openai_client) {
    using time_utils::elapsed_ms;
    using time_utils::now_steady;
    using time_utils::now_system;
    using time_utils::to_iso8601_ms;

    const auto now = now_system();

    const auto token = driver.turnToken();
    if (token.stop_possible() && consent_provider)
        consent_provider->beginTurn();
    std::stop_callback cancel(token, [this] {
        if (consent_provider)
            consent_provider->cancelTurn();
    });

    if (history.empty()) {
        // System prompt é o primeiro
        auto tools = tool_registry->topKDocs("", 16);

        auto system_prompt = prompt_manager->buildSystemPrompt(*this);
        if (brain_store) {
            brain_store->insertPromptLog(
                "", session_info.id, "system", session_info.model,
                session_info.model_version, system_prompt, "", 0, 0,
                std::chrono::milliseconds{0});
        }

        Message system_msg{.id = 0,
                           .role = MessageRole::System,
                           .content = system_prompt,
                           .session_id = session_info.id,
                           .created_at = to_iso8601_ms(now),
                           .updated_at = to_iso8601_ms(now),
                           .duration = std::chrono::milliseconds{0},
                           .token_count = 0};
        add_to_history(system_msg);
    }

    Message user_msg{.id = 0,
                     .role = MessageRole::User,
                     .content = std::string(input),
                     .session_id = session_info.id,
                     .created_at = to_iso8601_ms(now),
                     .updated_at = to_iso8601_ms(now),
                     .duration = std::chrono::milliseconds{0},
                     .token_count = 0};
    add_to_history(user_msg);

    if (done_task_signal) {
        done_task_signal->reset();
    }

    std::string full_reply;
    int iterations = 0;
    int idle_turns = 0;

    const auto timeout = driver.timeout();
    const auto deadline =
        timeout ? std::optional<
                      std::chrono::steady_clock::time_point>{now_steady() +
                                                             *timeout}
                : std::nullopt;

    while (true) {
        if (driver.stop_requested()) {
            break;
        }

        if (deadline && now_steady() > *deadline) {
            break;
        }

        if (!options.auto_approve && iterations >= options.max_iterations) {
            break;
        }

        if (driver.should_finish(idle_turns)) {
            break;
        }

        // Processa injeções pendentes vindas da TUI (soft stop).
        while (auto injection = driver.next_injection()) {
            const auto now_injection = now_system();
            Message injected_msg{.id = 0,
                                 .role = MessageRole::User,
                                 .content = std::move(*injection),
                                 .session_id = session_info.id,
                                 .created_at = to_iso8601_ms(now_injection),
                                 .updated_at = to_iso8601_ms(now_injection),
                                 .duration = std::chrono::milliseconds{0},
                                 .token_count = 0};
            add_to_history(injected_msg);
        }

        if (driver.stop_requested())
            break;
        driver.on_inference_start();
        iterations++;

        auto req = llm::buildRequest(options, messages_cache);
        llm::ChatStreamer streamer(openai_client);
        const auto start = now_steady();
        llm::Usage usage{};
        auto turn = streamer.streamReply(std::move(req), driver,
                                         options.tool_mode, &usage);
        const auto &reply = turn.text;
        const auto end = now_steady();
        const auto duration = elapsed_ms(start, end);

        // Never persist or execute a partial tool call after cancellation.
        if (driver.stop_requested() || !turn.completed) {
            break;
        }
        full_reply += reply;

        const auto now_after = now_system();
        Message assistant_msg{
            .id = 0,
            .role = MessageRole::Assistant,
            .content = reply,
            .session_id = session_info.id,
            .created_at = to_iso8601_ms(now_after),
            .updated_at = to_iso8601_ms(now_after),
            .duration = duration,
            .token_count = static_cast<unsigned int>(
                usage.total_tokens >= 0 ? usage.total_tokens : 0)};
        if (!turn.call_id.empty()) {
            assistant_msg.content += turn.code;
            assistant_msg.protocol_json = nlohmann::json{
                {"mode", static_cast<int>(options.tool_mode)},
                {"call_id", turn.call_id}, {"output", std::move(turn.output)}}.dump();
        }
        add_to_history(assistant_msg);
        if (brain_store) {
            brain_store->insertPromptLog(
                "", session_info.id, "assistant", session_info.model,
                session_info.model_version, "", reply, 0,
                usage.total_tokens >= 0 ? usage.total_tokens : 0, duration);
        }

        if (stats_recorder && usage.total_tokens >= 0) {
            stats_recorder->incrementTokenCount(usage.total_tokens);
        }

        AgentAction action;
        if (options.tool_mode == app::ToolMode::Tagged) {
            action = AgentAction::parse(reply);
        } else if (!turn.call_id.empty()) {
            action.lua_code = std::move(turn.code);
            action.has_code = true;
        }

        if (!action.has_code) {
            idle_turns++;
            break;
        }
        idle_turns = 0;

        {
            const auto lua_start = now_steady();
            driver.on_activity(AgentActivity::ExecutingLua);
            auto lua_result = [&] {
                struct ResetDriver {
                    IAgentDriver *&slot;
                    ~ResetDriver() { slot = nullptr; }
                } reset{executing_driver};
                executing_driver = &driver;
                return luaContext.execute(
                    action.lua_code, [&] { return driver.stop_requested(); },
                    [&](const LuaStats &sample) { driver.on_lua_stats(sample); });
            }();
            const auto lua_end = now_steady();
            const auto lua_duration = elapsed_ms(lua_start, lua_end);

            const bool success = lua_result.has_value();
            const std::string summary =
                success ? *lua_result : lua_result.error();
            driver.on_tool_result("lua", success, summary);

            // Persist tool invocation-style log for Lua (and mirror to
            // execution log)
            if (brain_store || execution_logger) {
                ToolMetadata meta{.name = "lua",
                                  .description = "inline lua execution",
                                  .arguments = {},
                                  .usage_example = "",
                                  .returns = "",
                                  .danger_tags = {},
                                  .is_sensitive = false,
                                  .always_show_in_prompt = false};
                ToolInvocationContext ctx{
                    meta,                         // metadata
                    std::string(action.lua_code), // store script
                    0,                            // estimated_token_cost
                    lua_duration,                 // estimated_latency
                    session_info};
                ToolDecision decision{}; // default allow

                if (brain_store) {
                    brain_store->insertToolInvocation(
                        ctx, decision, lua_duration,
                        std::chrono::milliseconds{0}, success, summary);
                    brain_store->insertExecutionLog(
                        "", session_info.id, action.lua_code, summary,
                        success ? "" : summary, 0, lua_duration, &luaContext.lastStats());
                }

                if (execution_logger) {
                    execution_logger->logToolEvent(ctx, decision, lua_duration,
                                                   success, summary,
                                                   session_info);
                }
            }

            const auto now_tool = now_system();
            Message tool_msg{.id = 0,
                             .role = MessageRole::Tool,
                             .content = summary,
                             .session_id = session_info.id,
                             .created_at = to_iso8601_ms(now_tool),
                             .updated_at = to_iso8601_ms(now_tool),
                             .duration = lua_duration,
                             .token_count = 0};
            if (!turn.call_id.empty())
                tool_msg.protocol_json = nlohmann::json{{"call_id", turn.call_id}}.dump();
            add_to_history(tool_msg);
        }

        if (done_task_signal && done_task_signal->consume()) {
            break;
        }
    }

    return full_reply;
}

ToolDecision Agent::evaluate_tool_consent(const ToolInvocationContext &ctx) {
    if (!consent_provider) {
        return {};
    }
    return consent_provider->requestToolUse(ctx);
}

std::shared_ptr<ToolRegistry> Agent::get_tool_registry() const {
    return tool_registry;
}

std::shared_ptr<IPromptManager> Agent::get_prompt_manager() const {
    return prompt_manager;
}

std::shared_ptr<IToolConsentProvider> Agent::get_consent_provider() const {
    return consent_provider;
}

const SessionInfo &Agent::get_session_info() const { return session_info; }

void Agent::persist_message(Message &msg) {
    if (brain_store) {
        brain_store->insertMessage(msg);
    }
    if (execution_logger) {
        execution_logger->logMessage(msg, session_info);
    }
}

void Agent::add_to_history(Message msg) {
    history.emplace_back(std::move(msg));
    persist_message(history.back()); // Updates the ID in history.back()
    append_to_cache(history.back());
    prune_context();
}

void Agent::prune_context() {
    // Keep the system prompt and a recent window. SQLite retains the full
    // session.
    if (history.size() <= kMaxHistory)
        return;
    const auto first = history.front().role == MessageRole::System ? 1 : 0;
    auto end = history.end() - kMaxHistory + first;
    // Avoid starting the retained context with an orphaned tool response.
    auto next_user = std::find_if(end, history.end(), [](const Message &msg) {
        return msg.role == MessageRole::User;
    });
    if (next_user != history.end())
        end = next_user;
    const auto offset = end - history.begin();
    history.erase(history.begin() + first, end);
    messages_cache.erase(messages_cache.begin() + first,
                         messages_cache.begin() + offset);
}

std::string Agent::prune_message(const Message &msg_ref) const {
    if (msg_ref.content.size() <= options.max_tool_out_bytes) {
        return msg_ref.content;
    }

    std::string_view TAG_OPEN = "<truncated>";
    std::string_view TAG_CLOSE = "</truncated>";

    if (msg_ref.id == 0) {
        // Não tem ID?!
        size_t total = TAG_OPEN.size() + TAG_CLOSE.size();
        if (total > options.max_tool_out_bytes) {
            total = 0;
        } else {
            total = options.max_tool_out_bytes - total;
        }
        const auto safe_prefix =
            utf8::prefix_by_bytes(std::string_view(msg_ref.content), total);
        return std::format("{}{}{}", TAG_OPEN, safe_prefix, TAG_CLOSE);
    }

    /**
     * TODO: deixar dinâmico a seleção de tools
     */
    std::string dbtools =
        std::format("TOTAL IN BYTES ORIGINAL: {}\n READ IT IN BLOCKS WITH THE "
                    "TOOL(S):\ndb.head('messages', {}, 'content', "
                    "offset_bytes, bytes_to_read)\n",
                    msg_ref.content.size(), msg_ref.id);

    size_t overhead = dbtools.size() + TAG_OPEN.size() + TAG_CLOSE.size() + 5;

    if (overhead > options.max_tool_out_bytes) {
        return std::format("{}...{}\n{}", TAG_OPEN, TAG_CLOSE, dbtools);
    }

    size_t msgsize = options.max_tool_out_bytes - overhead;

    const auto safe_prefix =
        utf8::prefix_by_bytes(std::string_view(msg_ref.content), msgsize);
    return std::format("{}{}{}\n{}", TAG_OPEN, safe_prefix, TAG_CLOSE, dbtools);
}

void Agent::append_to_cache(const Message &msg_ref) {
    std::string add_id;

    if (!msg_ref.protocol_json.empty()) {
        messages_cache.push_back({
            {"role", msg_ref.role_to_string()},
            {"content", prune_message(msg_ref)},
            {"native", nlohmann::json::parse(msg_ref.protocol_json)}});
        return;
    }
    if (msg_ref.id != 0 && options.tool_mode == app::ToolMode::Tagged) {
        add_id = std::format("\n<id>{}</id>\n", msg_ref.id);
    }

    std::string message = prune_message(msg_ref);

    if (options.tool_mode == app::ToolMode::Tagged &&
        !options.supports_tool_role && msg_ref.role == MessageRole::Tool) {
        auto content =
            std::format("{}\n{}\n{}{}", TOOL_RESPONSE_TAG_OPEN,
                        std::move(message), TOOL_RESPONSE_TAG_CLOSE, add_id);
        messages_cache.push_back({{"role", "user"}, {"content", content}});
    } else {
        messages_cache.push_back(
            {{"role", msg_ref.role_to_string()},
             {"content", (add_id.empty() ? std::move(message)
                                         : std::move(message) + add_id)}});
    }
}
