#include <gtest/gtest.h>

#include "agent.hpp"
#include "agent_runtime.hpp"
#ifdef CPPLLMCODER_MCP
#include "fs_tools.hpp"
#include "mcp_tools.hpp"
#include "tool_registry.hpp"
#endif
#include "llm_chat_streamer.hpp"
#include "mock_openai_server.hpp"
#include "prompt_manager.hpp"

extern "C" {
#include <utf8proc.h>
}

#include <atomic>
#include <future>
#include <nlohmann/json.hpp>
#include <openai/openai.hpp>
#include <optional>
#include <queue>
#include <string>

using nlohmann::json;

namespace {

struct TestDriver : public IAgentDriver {
    std::vector<std::string> tokens;
    std::vector<std::string> turn_complete;
    struct ToolEvent {
        std::string name;
        bool success;
        std::string summary;
    };
    std::vector<ToolEvent> tool_events;

    std::atomic<bool> stop_flag{false};
    size_t stop_after_tokens = 0;
    std::queue<std::string> injections;

    void on_token(std::string_view token) override {
        tokens.emplace_back(token);
        if (stop_after_tokens > 0 && tokens.size() >= stop_after_tokens) {
            stop_flag.store(true);
        }
    }

    void on_turn_complete(std::string_view response) override {
        turn_complete.emplace_back(response);
    }

    void on_tool_result(std::string_view tool_name, bool success,
                        std::string_view summary) override {
        tool_events.push_back(
            {std::string(tool_name), success, std::string(summary)});
    }

    bool stop_requested() const override {
        return stop_flag.load(std::memory_order_relaxed);
    }

    void request_stop() override { stop_flag.store(true); }

    std::optional<std::string> next_injection() override {
        if (injections.empty()) {
            return std::nullopt;
        }
        auto msg = std::move(injections.front());
        injections.pop();
        return msg;
    }

    void inject(std::string message) override {
        injections.push(std::move(message));
    }

    std::optional<std::chrono::milliseconds> timeout() const override {
        return std::nullopt;
    }

    bool should_finish(int) const override { return false; }
};

class NullToolRegistry : public ToolRegistry {
  public:
    void registerTool(std::shared_ptr<ITool>) override {}
    std::shared_ptr<ITool> findTool(std::string_view) const override {
        return nullptr;
    }
    std::vector<ToolMetadata> listMetadata() const override { return {}; }
    void forEach(const std::function<void(const ToolMetadata &, const ITool &)>
                     &fn) const override {
        (void)fn;
    }
    std::vector<ToolDocView> topKDocs(std::string_view, size_t) const override {
        return {};
    }
};

class NullPromptManager : public IPromptManager {
  public:
    std::string buildSystemPrompt(const Agent & /*agent*/) const override {
        return {};
    }
    std::string
    buildToolDecisionPrompt(const ToolInvocationContext &) const override {
        return {};
    }
};

class AllowAllConsent : public IToolConsentProvider {
  public:
    ToolDecision requestToolUse(const ToolInvocationContext &) override {
        return {};
    }
};

class NullLogger : public IExecutionLogger {
  public:
    void logMessage(const Message &, const SessionInfo &) override {}
    void logToolEvent(const ToolInvocationContext &, const ToolDecision &,
                      std::chrono::milliseconds, bool, std::string_view,
                      const SessionInfo &) override {}
};

class CounterStats : public IStatsRecorder {
  public:
    void incrementTokenCount(int delta) override {
        if (delta > 0) {
            total += static_cast<size_t>(delta);
        }
    }
    size_t totalTokens() const override { return total; }

  private:
    size_t total = 0;
};

app::Options make_opts(std::string db_path, const std::string &endpoint) {
    app::Options opts;
    opts.db_path = std::move(db_path);
    opts.endpoint = endpoint;
    opts.model = "mock-model";
    opts.max_iterations = 1;
    return opts;
}

bool is_valid_utf8(std::string_view text) {
    const auto *ptr = reinterpret_cast<const utf8proc_uint8_t *>(text.data());
    utf8proc_ssize_t remaining = static_cast<utf8proc_ssize_t>(text.size());

    while (remaining > 0) {
        utf8proc_int32_t codepoint = 0;
        const utf8proc_ssize_t size =
            utf8proc_iterate(ptr, remaining, &codepoint);
        if (size <= 0) {
            return false;
        }
        ptr += size;
        remaining -= size;
    }
    return true;
}

} // namespace

TEST(ChatStreamer, StopsOnDriverRequest) {
    test_support::MockOpenAIServer server;
    try {
        server.start();
    } catch (...) {
        GTEST_SKIP() << "mock server unavailable";
        return;
    }
    if (server.port() <= 0) {
        GTEST_SKIP() << "mock server not available";
        return;
    }

    openai::OpenAI openai{"dummy", "", false, server.baseUrl() + "/v1/"};
    llm::ChatStreamer streamer(openai);
    TestDriver driver;
    driver.stop_after_tokens = 1;

    json req;
    req["model"] = "mock-model";
    req["messages"] = {{{"role", "user"}, {"content", "hi"}}};
    req["stream"] = true;

    const std::string reply = streamer.stream(req, driver);

    EXPECT_EQ(reply, "hello ");
    ASSERT_EQ(driver.turn_complete.size(), 1u);
    EXPECT_EQ(driver.turn_complete[0], "hello ");
    EXPECT_GE(driver.tokens.size(), 1u);

    server.stop();
}

TEST(ChatStreamer, CapturesUsageWhenPresent) {
    test_support::MockOpenAIServer server;
    server.setChatStreamHandler([](const json &body, httplib::Response &res) {
        (void)body;
        res.set_chunked_content_provider("text/event-stream", [](size_t,
                                                                 httplib::
                                                                     DataSink &
                                                                         sink) {
            std::string stream;
            stream +=
                "data: {\"choices\":[{\"delta\":{\"content\":\"foo\"}}]}\n\n";
            stream += "data: "
                      "{\"choices\":[],\"usage\":{\"prompt_tokens\":5,"
                      "\"completion_tokens\":2,\"total_tokens\":7}}\n\n";
            stream += "data: [DONE]\n\n";
            sink.write(stream.data(), stream.size());
            sink.done();
            return true;
        });
    });
    try {
        server.start();
    } catch (...) {
        GTEST_SKIP() << "mock server unavailable";
        return;
    }
    if (server.port() <= 0) {
        GTEST_SKIP() << "mock server not available";
        return;
    }

    openai::OpenAI openai{"dummy", "", false, server.baseUrl() + "/v1/"};
    llm::ChatStreamer streamer(openai);
    TestDriver driver;
    llm::Usage usage{};

    json req;
    req["model"] = "mock-model";
    req["messages"] = {{{"role", "user"}, {"content", "hi"}}};
    req["stream"] = true;
    req["stream_options"] = {{"include_usage", true}};

    const std::string reply = streamer.stream(req, driver, &usage);

    EXPECT_EQ(reply, "foo");
    EXPECT_EQ(usage.total_tokens, 7);
    EXPECT_EQ(usage.prompt_tokens, 5);
    EXPECT_EQ(usage.completion_tokens, 2);
    server.stop();
}

TEST(AgentRunStep, KeepsLuaGlobalsAcrossUserTurns) {
    test_support::MockOpenAIServer server;
    server.setChatStreamHandler([](const json &body, httplib::Response &res) {
        const auto &messages = body.at("messages");
        const auto &input =
            messages.back().at("content").get_ref<const std::string &>();
        const std::string reply = input.starts_with("save") ? R"lua(<code>
            local temporary = 40
            saved = {n=temporary}
            function add(n) return saved.n + n end
            return saved.n
        </code>)lua"
                                                            : R"lua(<code>
            return add(2),temporary,saved.n
        </code>)lua";
        json chunk;
        chunk["choices"][0]["delta"]["content"] = reply;
        res.set_content("data: " + chunk.dump() + "\n\ndata: [DONE]\n\n",
                        "text/event-stream");
    });
    try {
        server.start();
    } catch (...) {
        GTEST_SKIP() << "mock server unavailable";
    }

    auto opts = make_opts(":memory:", server.baseUrl() + "/v1/");
    Agent agent(opts, std::make_shared<NullToolRegistry>(),
                std::make_shared<DefaultPromptManager>(),
                std::make_shared<AllowAllConsent>(),
                std::make_shared<NullLogger>(),
                std::make_shared<CounterStats>());
    openai::OpenAI openai{"dummy", "", false, opts.endpoint};
    TestDriver driver;
    agent.run_step("save", driver, openai);
    agent.run_step("reuse", driver, openai);
    server.stop();

    ASSERT_EQ(driver.tool_events.size(), 2u);
    EXPECT_EQ(driver.tool_events[0].summary, "40");
    EXPECT_EQ(driver.tool_events[1].summary, "[42,null,40]");
    const auto cache = agent.get_messages_cache();
    const auto &prompt =
        cache.front().at("content").get_ref<const std::string &>();
    EXPECT_NE(prompt.find("Lua globals persist"), std::string::npos);
    EXPECT_NE(prompt.find("Lua checkpoint"), std::string::npos);
    EXPECT_TRUE(cache.back().at("content").get<std::string>().starts_with(
        "[42,null,40]"));
}

TEST(AgentRunStep, StreamsAndPersistsAssistant) {
    test_support::MockOpenAIServer server;
    server.setChatStreamHandler([](const json &body, httplib::Response &res) {
        (void)body;
        res.set_chunked_content_provider("text/event-stream", [](size_t,
                                                                 httplib::
                                                                     DataSink &
                                                                         sink) {
            std::string stream;
            stream += "data: {\"choices\":[{\"delta\":{\"content\":\"hello "
                      "\"}}]}\n\n";
            stream +=
                "data: {\"choices\":[{\"delta\":{\"content\":\"world\"}}]}\n\n";
            stream += "data: "
                      "{\"choices\":[],\"usage\":{\"prompt_tokens\":3,"
                      "\"completion_tokens\":2,\"total_tokens\":5}}\n\n";
            stream += "data: [DONE]\n\n";
            sink.write(stream.data(), stream.size());
            sink.done();
            return true;
        });
    });
    try {
        server.start();
    } catch (...) {
        GTEST_SKIP() << "mock server unavailable";
        return;
    }
    if (server.port() <= 0) {
        GTEST_SKIP() << "mock server not available";
        return;
    }

    auto opts = make_opts(":memory:", server.baseUrl() + "/v1/");
    auto tools = std::make_shared<NullToolRegistry>();
    auto prompts = std::make_shared<NullPromptManager>();
    auto consent = std::make_shared<AllowAllConsent>();
    auto logger = std::make_shared<NullLogger>();
    auto stats = std::make_shared<CounterStats>();
    Agent agent(opts, tools, prompts, consent, logger, stats);

    openai::OpenAI openai{"dummy", "", false, server.baseUrl() + "/v1/"};
    TestDriver driver;

    const std::string reply = agent.run_step("hi", driver, openai);

    EXPECT_EQ(reply, "hello world");
    ASSERT_EQ(driver.turn_complete.size(), 1u);
    EXPECT_EQ(driver.turn_complete[0], "hello world");
    EXPECT_GE(driver.tokens.size(), 2u);
    EXPECT_EQ(stats->totalTokens(), 5u);

    server.stop();
}

TEST(AgentRunStep, ExecutesLuaWhenCodePresent) {
    test_support::MockOpenAIServer server;
    server.setChatStreamHandler([](const json &body, httplib::Response &res) {
        (void)body;
        res.set_chunked_content_provider("text/event-stream", [](size_t,
                                                                 httplib::
                                                                     DataSink &
                                                                         sink) {
            std::string stream;
            stream +=
                "data: {\"choices\":[{\"delta\":{\"content\":\"<code>return "
                "'ok'</code>\"}}]}\n\n";
            stream += "data: [DONE]\n\n";
            sink.write(stream.data(), stream.size());
            sink.done();
            return true;
        });
    });

    try {
        server.start();
    } catch (...) {
        GTEST_SKIP() << "mock server unavailable";
        return;
    }
    if (server.port() <= 0) {
        GTEST_SKIP() << "mock server not available";
        return;
    }

    auto opts = make_opts(":memory:", server.baseUrl() + "/v1/");
    auto tools = std::make_shared<NullToolRegistry>();
    auto prompts = std::make_shared<NullPromptManager>();
    auto consent = std::make_shared<AllowAllConsent>();
    auto logger = std::make_shared<NullLogger>();
    auto stats = std::make_shared<CounterStats>();
    Agent agent(opts, tools, prompts, consent, logger, stats);

    openai::OpenAI openai{"dummy", "", false, server.baseUrl() + "/v1/"};
    TestDriver driver;

    const std::string reply = agent.run_step("hi", driver, openai);

    EXPECT_EQ(reply, "<code>return 'ok'</code>");
    ASSERT_EQ(driver.turn_complete.size(), 1u);
    EXPECT_EQ(driver.turn_complete[0], "<code>return 'ok'</code>");
    ASSERT_EQ(driver.tool_events.size(), 1u);
    EXPECT_TRUE(driver.tool_events[0].success);
    EXPECT_EQ(driver.tool_events[0].summary, "ok");

    server.stop();
}

TEST(AgentRunStep, ExecutesLuaCompressOutput) {
    test_support::MockOpenAIServer server;
    server.setChatStreamHandler([](const json &body, httplib::Response &res) {
        (void)body;
        res.set_chunked_content_provider("text/event-stream", [](size_t,
                                                                 httplib::
                                                                     DataSink &
                                                                         sink) {
            std::string stream;
            stream +=
                "data: {\"choices\":[{\"delta\":{\"content\":\"<code>return "
                "string.rep('a', 1024)</code>\"}}]}\n\n";
            stream += "data: [DONE]\n\n";
            sink.write(stream.data(), stream.size());
            sink.done();
            return true;
        });
    });

    try {
        server.start();
    } catch (...) {
        GTEST_SKIP() << "mock server unavailable";
        return;
    }
    if (server.port() <= 0) {
        GTEST_SKIP() << "mock server not available";
        return;
    }

    auto opts = make_opts(":memory:", server.baseUrl() + "/v1/");

    opts.max_tool_out_bytes = 256;

    auto tools = std::make_shared<NullToolRegistry>();
    auto prompts = std::make_shared<NullPromptManager>();
    auto consent = std::make_shared<AllowAllConsent>();
    auto logger = std::make_shared<NullLogger>();
    auto stats = std::make_shared<CounterStats>();
    Agent agent(opts, tools, prompts, consent, logger, stats);

    openai::OpenAI openai{"dummy", "", false, server.baseUrl() + "/v1/"};
    TestDriver driver;

    const std::string reply = agent.run_step("hi", driver, openai);

    EXPECT_EQ(reply, "<code>return string.rep('a', 1024)</code>");
    ASSERT_EQ(driver.turn_complete.size(), 1u);
    EXPECT_EQ(driver.turn_complete[0],
              "<code>return string.rep('a', 1024)</code>");
    ASSERT_EQ(driver.tool_events.size(), 1u);
    EXPECT_TRUE(driver.tool_events[0].success);
    EXPECT_FALSE(driver.tool_events[0].summary.find_first_not_of('a') !=
                 std::string::npos)
        << driver.tool_events[0].summary;

    auto cache = agent.get_messages_cache();

    auto back = cache.back();

    // The tool output should be truncated in the cache
    EXPECT_LT(back["content"].get<std::string>().size(),
              opts.max_tool_out_bytes + 32)
        << back["content"];
    EXPECT_EQ(back["role"], "tool");

    server.stop();
}

TEST(AgentRunStep, CompressesUnicodeToolOutputWithoutBreakingUtf8) {
    test_support::MockOpenAIServer server;
    server.setChatStreamHandler([](const json &body, httplib::Response &res) {
        (void)body;
        res.set_chunked_content_provider("text/event-stream", [](size_t,
                                                                 httplib::
                                                                     DataSink &
                                                                         sink) {
            std::string stream;
            stream +=
                "data: {\"choices\":[{\"delta\":{\"content\":\"<code>return "
                "string.rep('\xF0\x9F\x98\x80', 256)</code>\"}}]}\n\n";
            stream += "data: [DONE]\n\n";
            sink.write(stream.data(), stream.size());
            sink.done();
            return true;
        });
    });

    try {
        server.start();
    } catch (...) {
        GTEST_SKIP() << "mock server unavailable";
        return;
    }
    if (server.port() <= 0) {
        GTEST_SKIP() << "mock server not available";
        return;
    }

    auto opts = make_opts(":memory:", server.baseUrl() + "/v1/");
    opts.max_tool_out_bytes = 128;

    auto tools = std::make_shared<NullToolRegistry>();
    auto prompts = std::make_shared<NullPromptManager>();
    auto consent = std::make_shared<AllowAllConsent>();
    auto logger = std::make_shared<NullLogger>();
    auto stats = std::make_shared<CounterStats>();
    Agent agent(opts, tools, prompts, consent, logger, stats);

    openai::OpenAI openai{"dummy", "", false, server.baseUrl() + "/v1/"};
    TestDriver driver;

    (void)agent.run_step("hi", driver, openai);

    const auto cache = agent.get_messages_cache();
    const auto back = cache.back();
    const auto content = back["content"].get<std::string>();

    EXPECT_EQ(back["role"], "tool");
    EXPECT_TRUE(is_valid_utf8(content)) << content;

    server.stop();
}

#ifdef CPPLLMCODER_MCP
TEST(AgentRunStep, SendsOnlyFinalLuaResultAfterChainedCalls) {
    json next_messages;
    test_support::MockOpenAIServer server;
    server.setChatStreamHandler([&](const json &body, httplib::Response &res) {
        const auto &messages = body.at("messages");
        const bool first = messages.size() == 2;
        if (!first)
            next_messages = messages;
        const std::string reply = first ? R"lua(<code>
            local file = fs.read("CMakeLists.txt", 0, 512)
            local a = assert(mcp.one.echo({source=file.data}))
            local name = a.structuredContent.source:match("project%((%w+)")
            local b = assert(mcp.two.echo({name=assert(name)}))
            return table.concat({"Projeto", b.structuredContent.name}, " = ")
        </code>)lua" : "done";
        json chunk;
        chunk["choices"][0]["delta"]["content"] = reply;
        res.set_content("data: " + chunk.dump() + "\n\ndata: [DONE]\n\n",
                        "text/event-stream");
    });
    try {
        server.start();
    } catch (...) {
        GTEST_SKIP() << "mock server unavailable";
    }
    auto opts = make_opts(":memory:", server.baseUrl() + "/v1/");
    opts.max_iterations = 2;
    auto tools = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*tools, CMAKE_SOURCE_DIR);
    registerMcpTools(*tools, {{"one", MOCK_MCP_SERVER}, {"two", MOCK_MCP_SERVER}});
    Agent agent(opts, tools, std::make_shared<DefaultPromptManager>(),
                std::make_shared<AllowAllConsent>(), std::make_shared<NullLogger>(),
                std::make_shared<CounterStats>());
    openai::OpenAI openai{"dummy", "", false, opts.endpoint};
    TestDriver driver;
    agent.run_step("Retorne apenas o nome do projeto", driver, openai);
    server.stop();

    ASSERT_EQ(driver.tool_events.size(), 1u);
    const auto &event = driver.tool_events.front();
    ASSERT_TRUE(event.success) << event.summary;
    EXPECT_EQ(event.name, "lua");
    EXPECT_EQ(event.summary, "Projeto = cppllmcoder");
    ASSERT_EQ(next_messages.size(), 4u);
    EXPECT_EQ(next_messages.back().at("role"), "tool");
    EXPECT_TRUE(next_messages.back().at("content").get<std::string>().starts_with(
        event.summary));
    EXPECT_EQ(next_messages.dump().find("cmake_minimum_required"), std::string::npos);
}
#endif

TEST(ChatStreamer, DriverCanCancelBeforeServerSendsHeaders) {
    using namespace std::chrono_literals;
    std::promise<void> received;
    std::promise<void> release;
    auto gate = release.get_future().share();
    test_support::MockOpenAIServer server;
    server.setRawChatHandler([&](const json &, httplib::Response &res) {
        received.set_value();
        gate.wait_for(10s);
        res.set_content("data: [DONE]\n\n", "text/event-stream");
    });
    server.start();
    openai::OpenAI client{"dummy", "", false, server.baseUrl() + "/v1/"};
    client.setTimeouts(2s, 10s);
    llm::ChatStreamer streamer(client);
    TestDriver driver;
    auto result = std::async(std::launch::async, [&] {
        return streamer.stream({{"model", "mock-model"},
                                {"messages", json::array()},
                                {"stream", true}},
                               driver);
    });
    EXPECT_EQ(received.get_future().wait_for(5s), std::future_status::ready);
    driver.request_stop();
    auto status = result.wait_for(5s);
    release.set_value();
    EXPECT_EQ(status, std::future_status::ready);
    EXPECT_TRUE(result.get().empty());
    EXPECT_TRUE(driver.tokens.empty());
}

TEST(AgentRunStep, ResponsesUsesRawLuaAndCorrelatesItsResult) {
    test_support::MockOpenAIServer server;
    std::vector<json> requests;
    server.setChatStreamHandler([&](const json &body, httplib::Response &res) {
        requests.push_back(body);
        const auto item = requests.size() == 1
            ? json::parse(R"({"type":"custom_tool_call","id":"ct_9","call_id":"call_1","name":"lua","input":"return 6*7"})")
            : json::parse(R"({"type":"message","role":"assistant","content":[{"type":"output_text","text":"done"}]})");
        json event = {{"type", "response.completed"},
                      {"response", {{"status", "completed"},
                                    {"output", json::array({item})}}}};
        res.set_content("data: " + event.dump() + "\n\n", "text/event-stream");
    });
    server.start();
    if (server.port() <= 0) GTEST_SKIP();
    auto opts = make_opts(":memory:", server.baseUrl() + "/v1/");
    opts.max_iterations = 2;
    opts.tool_mode = app::ToolMode::Responses;
    Agent agent(opts, std::make_shared<NullToolRegistry>(),
                std::make_shared<DefaultPromptManager>(),
                std::make_shared<AllowAllConsent>(),
                std::make_shared<NullLogger>(),
                std::make_shared<CounterStats>());
    openai::OpenAI client{"dummy", "", false, opts.endpoint};
    TestDriver driver;
    const auto reply = agent.run_step("multiply", driver, client);
    server.stop();

    ASSERT_EQ(driver.tool_events.size(), 1u);
    EXPECT_EQ(reply, "done");
    ASSERT_EQ(requests.size(), 2u);
    const auto prompt = requests[0].at("input").at(0).at("content").get<std::string>();
    EXPECT_EQ(prompt.find("<code>"), std::string::npos);
    EXPECT_NE(prompt.find("raw Lua"), std::string::npos);
    const auto &output = requests[1].at("input").back();
    EXPECT_EQ(output.at("type"), "custom_tool_call_output");
    EXPECT_EQ(output.at("call_id"), "call_1");
    EXPECT_EQ(output.at("output"), "42");
}

TEST(AgentRuntime, StreamingInjectionFollowsLuaOutputInEveryProtocol) {
    using namespace std::chrono_literals;
    using Mode = app::ToolMode;
    for (auto mode : {Mode::Tagged, Mode::ChatFunction, Mode::ChatCustom,
                      Mode::Responses}) {
        SCOPED_TRACE(static_cast<int>(mode));
        std::promise<void> streaming, release, done;
        auto resume = release.get_future().share();
        std::vector<json> requests;
        test_support::MockOpenAIServer server;
        server.setChatStreamHandler([&](const json &body,
                                        httplib::Response &res) {
            requests.push_back(body);
            const bool first = requests.size() == 1;
            const std::string code =
                "saved = 40\nif saved then return saved + 2 end";
            json event;
            if (mode == Mode::Responses) {
                json item =
                    first
                        ? json{{"type", "custom_tool_call"},
                               {"call_id", "call_id_1"},
                               {"name", "lua"},
                               {"input", code}}
                        : json::parse(
                              R"({"type":"message","role":"assistant","content":[{"type":"output_text","text":"done"}]})");
                event = {{"type", "response.completed"},
                         {"response",
                          {{"status", "completed"},
                           {"output", json::array({item})}}}};
            } else {
                auto &choice = event["choices"][0];
                choice["finish_reason"] = "stop";
                if (!first || mode == Mode::Tagged) {
                    choice["delta"]["content"] =
                        first ? "<code>" + code + "</code>" : "done";
                } else {
                    const bool fn = mode == Mode::ChatFunction;
                    const std::string type = fn ? "function" : "custom";
                    auto &call = choice["delta"]["tool_calls"][0];
                    call = {{"index", 0}, {"id", "call_id_1"}, {"type", type}};
                    call[type]["name"] = "lua";
                    call[type][fn ? "arguments" : "input"] =
                        fn ? json{{"code", code}}.dump() : code;
                    choice["finish_reason"] = "tool_calls";
                }
            }
            const std::string payload =
                "data: " + event.dump() + "\n\n" +
                (mode == Mode::Responses ? "" : "data: [DONE]\n\n");
            res.set_chunked_content_provider(
                "text/event-stream",
                [&, first, payload](size_t, httplib::DataSink &sink) {
                    sink.write(payload.data(), 8);
                    if (first) {
                        streaming.set_value();
                        resume.wait();
                    }
                    sink.write(payload.data() + 8, payload.size() - 8);
                    sink.done();
                    return true;
                });
        });
        server.start();
        ASSERT_GT(server.port(), 0);
        auto opts = make_opts(":memory:", server.baseUrl() + "/v1/");
        opts.max_iterations = 2;
        opts.tool_mode = mode;
        Agent agent(opts, std::make_shared<NullToolRegistry>(),
                    std::make_shared<DefaultPromptManager>(),
                    std::make_shared<AllowAllConsent>(),
                    std::make_shared<NullLogger>(),
                    std::make_shared<CounterStats>());
        openai::OpenAI client{"dummy", "", false, opts.endpoint};
        auto bus = std::make_shared<AgentEventBus>();
        AgentRuntime runtime(bus, "main",
                             [&](std::string_view input, IAgentDriver &driver) {
                                 agent.run_step(input, driver, client);
                                 done.set_value();
                             });
        runtime.sendMessage("compute");
        EXPECT_EQ(streaming.get_future().wait_for(5s),
                  std::future_status::ready);
        runtime.sendMessage("also explain");
        release.set_value();
        EXPECT_EQ(done.get_future().wait_for(5s), std::future_status::ready);
        runtime.requestShutdown();
        runtime.join();
        server.stop();
        ASSERT_EQ(requests.size(), 2U);
        const auto &items =
            requests.back().at(mode == Mode::Responses ? "input" : "messages");
        ASSERT_GE(items.size(), 3U);
        const auto &history = agent.get_history();
        ASSERT_GE(history.size(), 3U);
        const auto &injected = history[history.size() - 2];
        const auto &tool = history[history.size() - 3];
        EXPECT_EQ(injected.content, "also explain");
        EXPECT_EQ(tool.content, "42");
        const auto wireText = [mode](const Message &msg) {
            return mode == Mode::Tagged ? msg.content + "\n<id>" +
                                              std::to_string(msg.id) + "</id>\n"
                                        : msg.content;
        };
        EXPECT_EQ(items.back().at("content"), wireText(injected));
        const auto &output = items[items.size() - 2];
        EXPECT_EQ(output.at(mode == Mode::Responses ? "output" : "content"),
                  wireText(tool));
        if (mode != Mode::Tagged) {
            EXPECT_EQ(
                output.at(mode == Mode::Responses ? "call_id" : "tool_call_id"),
                "call_id_1");
        }
        EXPECT_EQ(runtime.snapshot().turn_id, 1U);
        EXPECT_EQ(runtime.snapshot().inference_id, 2U);
        EXPECT_EQ(agent.get_lua_context().execute("return saved").value(),
                  "40");
    }
}
