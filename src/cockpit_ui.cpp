#include "cockpit_ui.hpp"

#include "agent_runtime.hpp"
#include "getenv.hpp"
#include "mcp_tools.hpp"
#include "utils/utf8_text.hpp"

#include "cockpit/commands.hpp"
#include "cockpit/database.hpp"
#include "cockpit/model.hpp"
#include "cockpit/views.hpp"
#include "cockpit_runtime.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <format>
#include <iterator>
#include <mutex>
#include <openai/openai.hpp>
#include <thread>
#include <utility>

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>

using namespace ftxui;

namespace {
struct BracketedPasteGuard {
    BracketedPasteGuard() {
        std::fputs("\033[?2004h", stdout);
        std::fflush(stdout);
    }

    ~BracketedPasteGuard() {
        std::fputs("\033[?2004l", stdout);
        std::fflush(stdout);
    }
};

void initializeSession(CockpitState &cockpit, CockpitAppDeps &deps) {
    auto &cfg = deps.options;
    auto &runtime = deps.runtime;
    auto &agent = *deps.agent;
    cockpit.session_id = agent.get_session_info().id;
    cockpit.workspace = cfg.workdir;
    cockpit.model = cfg.model;
    cockpit.branch = detectGitBranch();
    cockpit.mission = "Awaiting operator input...";
    cockpit.db_path = cfg.db_path;
    cockpit.mode = cfg.auto_approve ? AgentMode::Agent : AgentMode::Guide;
    cockpit.auto_approve = cfg.auto_approve;
    if (runtime.tools) {
        cockpit.tools = buildToolItemsFromRegistry(*runtime.tools);
    }
    if (cfg.restore_history) {
        const auto &restored = agent.get_history();
        for (const auto &msg : restored) {
            if (msg.role == MessageRole::System &&
                msg.content != Agent::kLuaResetNotice) {
                continue;
            }
            ChatItem item{};
            item.role = msg.role == MessageRole::User ? ChatRole::User
                        : msg.role == MessageRole::Assistant
                            ? ChatRole::Assistant
                        : msg.role == MessageRole::System ? ChatRole::System
                                                          : ChatRole::Tool;
            item.text = msg.content;
            if (msg.role == MessageRole::Tool) {
                item.collapsible = true;
                item.expanded = false;
                item.preview_len = 200;
                item.title = std::format("[tool] {} bytes", msg.content.size());
            }
            cockpit.conversation.push_back(std::move(item));
        }
        if (!cockpit.conversation.empty()) {
            cockpit.selected_chat =
                static_cast<int>(cockpit.conversation.size()) - 1;
            cockpit.chat_scroll_position = 1.0F;
            cockpit.chat_auto_scroll = true;
            cockpit.current_action = "Session restored from history";
        }
    }
}
} // namespace

int runCockpitUi(CockpitAppDeps deps) {
    BracketedPasteGuard bracketed_paste_guard;
    cockpit::Model model;
    auto &state = model.state;
    initializeSession(state, deps);
    model.initialize();
    auto &agent = *deps.agent;
    auto auth_token = getenv_var("OPENAI_API_KEY");
    openai::OpenAI openai_client{std::string(auth_token), "", false,
                                 deps.options.endpoint};
    openai_client.setTimeouts(std::chrono::milliseconds{10000},
                              std::chrono::milliseconds{0});

    auto event_bus = std::make_shared<AgentEventBus>();
    std::mutex event_mutex;
    std::vector<AgentEvent> pending_events;
    std::vector<ApprovalItem> pending_approvals;
    std::optional<cockpit::DatabaseUpdate> pending_update;

    auto screen = ScreenInteractive::Fullscreen();
    screen.TrackMouse(true);

    deps.consent->set_request_callback(
        [&](const ToolInvocationContext &ctx, const std::string &approval_id) {
            ApprovalItem approval;
            approval.title = "Tool: " + ctx.metadata.name;
            approval.risk = ctx.metadata.is_sensitive ? "high" : "low";
            if (!ctx.metadata.danger_tags.empty()) {
                approval.risk = "medium";
            }
            approval.details =
                std::string(utf8::prefix_by_bytes(ctx.json_args, 120));
            approval.action_id = approval_id;

            {
                std::lock_guard lock(event_mutex);
                pending_approvals.push_back(std::move(approval));
            }
            screen.PostEvent(Event::Custom);
        });
    std::jthread bus_thread([&](std::stop_token stop) {
        while (auto ev = event_bus->wait_next(stop)) {
            {
                std::lock_guard lock(event_mutex);
                pending_events.push_back(std::move(*ev));
            }
            screen.PostEvent(Event::Custom);
        }
    });

    std::jthread database_thread(
        [&, path = state.db_path,
         session = state.session_id](std::stop_token stop) {
            using namespace std::chrono_literals;
            std::condition_variable_any timer;
            std::mutex timer_mutex;
            std::unique_lock timer_lock(timer_mutex);
            auto next_pointers = std::chrono::steady_clock::now();
            while (!stop.stop_requested()) {
                const auto now = std::chrono::steady_clock::now();
                auto update =
                    cockpit::readDatabase(path, session, now >= next_pointers);
                if (now >= next_pointers)
                    next_pointers = now + 5s;
                {
                    std::lock_guard lock(event_mutex);
                    if (pending_update && !update.pointers)
                        update.pointers = std::move(pending_update->pointers);
                    pending_update = std::move(update);
                }
                screen.PostEvent(Event::Custom);
                timer.wait_for(timer_lock, stop, 1s, [] { return false; });
            }
        });

#ifdef CPPLLMCODER_MCP
    model.rebuildMcp(agent.get_options().mcp_servers);
    struct McpResult {
        std::expected<std::string, std::string> result;
        std::vector<ToolItem> tools;
        std::map<std::string, std::string> servers;
    };
    std::optional<McpResult> mcp_result;
#endif
    AgentRuntime runtime(event_bus, "main",
                         [&](std::string_view message, IAgentDriver &driver) {
                             agent.run_step(message, driver, openai_client);
                         });
    cockpit::Commands commands{model, *deps.consent,
                               [&](const std::string &message) {
                                   return runtime.sendMessage(message);
                               },
                               runtime, [&] { return runtime.stopTurn(); }};
    commands.runtime = &runtime;
#ifdef CPPLLMCODER_MCP
    commands.start_mcp = [&](const std::string &command) {
        if (model.mcp_busy || !runtime.administer([&, command] {
                McpResult update;
                try {
                    update.result = manageMcp(agent, command);
                    if (update.result) {
                        update.tools =
                            buildToolItemsFromRegistry(*deps.runtime.tools);
                        update.servers = agent.get_options().mcp_servers;
                    }
                } catch (const std::exception &ex) {
                    update.result = std::unexpected(ex.what());
                }
                std::lock_guard lock(event_mutex);
                mcp_result = std::move(update);
            })) {
            state.current_action =
                "Busy. MCP changes are allowed between turns only";
            return false;
        }
        model.mcp_busy = true;
        state.current_action = "Updating MCP servers...";
        return true;
    };
#endif
    auto input = cockpit::composer(model, [&] { commands.submit(); });
    auto root = cockpit::layout(model, input, [&] {
        return runtime.snapshot().activity != AgentActivity::Idle ||
               model.mcp_busy;
    });
    screen.Loop(CatchEvent(root, [&](Event event) {
        if (event == Event::CtrlC) {
            screen.ExitLoopClosure()();
            return true;
        }
        if (event == Event::Custom) {
#ifdef CPPLLMCODER_MCP
            decltype(mcp_result) completed;
#endif
            std::vector<AgentEvent> drained;
            std::optional<cockpit::DatabaseUpdate> update;
            {
                std::lock_guard lock(event_mutex);
                drained.swap(pending_events);
#ifdef CPPLLMCODER_MCP
                completed.swap(mcp_result);
#endif
                update.swap(pending_update);
                state.approvals.insert(
                    state.approvals.end(),
                    std::make_move_iterator(pending_approvals.begin()),
                    std::make_move_iterator(pending_approvals.end()));
                pending_approvals.clear();
            }
            model.applyEvents(drained);
            const auto status = runtime.snapshot();
            state.lua_stats = status.lua;
            state.runtime_status = std::format(
                "{} {} · #{} · {} queued  ", activityName(status.activity),
                status.current_tool, status.turn_id, status.pending);
#ifdef CPPLLMCODER_MCP
            if (completed) {
                model.mcp_busy = false;
                if (completed->result) {
                    state.tools = std::move(completed->tools);
                    model.rebuildTools();
                    model.rebuildMcp(completed->servers);
                    state.current_action = *completed->result;
                } else {
                    state.current_action =
                        "MCP error: " + completed->result.error();
                }
                model.pushLog(LogKind::MCP, state.current_action);
                model.rebuildLogs();
            }
#endif
            commands.discardExpiredApprovals();
            if (update)
                model.applyDatabase(std::move(*update));
            if (deps.runtime.stats)
                state.estimated_tokens =
                    static_cast<int>(deps.runtime.stats->totalTokens());
            return true;
        }
        if (!root->OnEvent(event)) {
            commands.handleShortcut(event);
        }
        return true;
    }));
    runtime.requestShutdown();
    runtime.join();
    database_thread.request_stop();
    deps.consent->set_request_callback({});
    return 0;
}
