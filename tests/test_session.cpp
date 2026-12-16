#include "agent.hpp"
#include "brain_store.hpp"
#include "counter_stats.hpp"
#include "uuid_utils.hpp"
#include <chrono>
#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <string>

class DummyLogger : public IExecutionLogger {
  public:
    void logMessage(const Message &msg, const SessionInfo &session) override {
        log_message_called = true;
        last_session_id = session.id;
        last_message_content = msg.content;
    }

    void logToolEvent(const ToolInvocationContext &ctx, const ToolDecision &,
                      std::chrono::milliseconds, bool, std::string_view,
                      const SessionInfo &session) override {
        log_tool_called = true;
        last_session_id = session.id;
        last_tool_name = ctx.metadata.name;
    }

    bool log_message_called = false;
    bool log_tool_called = false;
    std::string last_session_id;
    std::string last_message_content;
    std::string last_tool_name;
};

TEST(AgentSession, GeneratesIdWhenMissing) {
    app::Options opts;
    opts.db_path = ":memory:";
    Agent agent(opts, nullptr, nullptr, nullptr, nullptr, nullptr);

    const auto &session = agent.get_session_info();
    EXPECT_FALSE(session.id.empty());
    EXPECT_EQ(session.model, opts.model);
    EXPECT_EQ(session.endpoint, opts.endpoint);
}

TEST(AgentSession, RespectsSessionIdOverride) {
    app::Options opts;
    opts.db_path = ":memory:";
    opts.session_id_override = "fixed-session";
    Agent agent(opts, nullptr, nullptr, nullptr, nullptr, nullptr);

    EXPECT_EQ(agent.get_session_info().id, "fixed-session");
}

TEST(LoggerInterface, ReceivesSessionId) {
    DummyLogger logger;

    Message msg{.id = 1,
                .role = MessageRole::User,
                .content = "hi",
                .session_id = "sess-1",
                .created_at = "t1",
                .updated_at = "t1",
                .duration = std::chrono::milliseconds{0},
                .token_count = 0};

    SessionInfo session{.id = "sess-1"};

    ToolMetadata meta{.name = "dummy"};
    ToolInvocationContext ctx{meta, "{}", 0, std::chrono::milliseconds{0},
                              session};

    logger.logMessage(msg, session);
    logger.logToolEvent(ctx, {}, std::chrono::milliseconds{0}, true, "ok",
                        session);

    EXPECT_TRUE(logger.log_message_called);
    EXPECT_TRUE(logger.log_tool_called);
    EXPECT_EQ(logger.last_session_id, "sess-1");
    EXPECT_EQ(logger.last_tool_name, "dummy");
}

TEST(AgentSession, RestoresHistoryFromDb) {
    namespace fs = std::filesystem;
    auto db_path = fs::temp_directory_path() / "cppllmcoder_restore.db";
    std::error_code ec;
    fs::remove(db_path, ec);

    {
        BrainStore store = BrainStore::open(db_path.string(),
                                            /*enable_vector=*/false);
        SessionInfo session;
        session.id = "sess-restore";
        session.model = "model-a";
        session.model_version = "v1";
        session.endpoint = "endpoint";
        session.temperature = 0.5;
        session.top_p = 0.9;
        session.top_k = 40;
        session.max_tokens = 1000;
        session.seed = 123;
        session.params_json = "{}";

        store.ensureSession(session);

        const std::string now = "2024-01-01 00:00:00.000";
        Message sys{.id = 0,
                    .role = MessageRole::System,
                    .content = "sys",
                    .session_id = session.id,
                    .created_at = now,
                    .updated_at = now,
                    .duration = std::chrono::milliseconds{0},
                    .token_count = 1};
        Message user{.id = 0,
                     .role = MessageRole::User,
                     .content = "hi",
                     .session_id = session.id,
                     .created_at = now,
                     .updated_at = now,
                     .duration = std::chrono::milliseconds{0},
                     .token_count = 2};
        store.insertMessage(sys);
        store.insertMessage(user);
    }

    app::Options opts;
    opts.db_path = db_path.string();
    opts.restore_session_id = "sess-restore";
    opts.session_id_override = "sess-restore";
    {
        Agent previous(opts, nullptr, nullptr, nullptr, nullptr, nullptr);
        ASSERT_TRUE(previous.get_lua_context().execute(R"lua(
            local n = 40
            function inc() n=n+1 end
            function get() return n end
            saved = {value=42, binary="a\0b", big=9007199254740993}
            saved.self = saved
            alias = saved
            function add(x) return saved.value+x end
            inc()
        )lua"));
    }
    opts.restore_history = true;

    Agent agent(opts, nullptr, nullptr, nullptr, nullptr, nullptr);

    const auto &hist = agent.get_history();
    ASSERT_EQ(hist.size(), 2);
    EXPECT_EQ(hist[0].role, MessageRole::System);
    EXPECT_EQ(hist[0].content, "sys");
    EXPECT_EQ(hist[1].role, MessageRole::User);
    EXPECT_EQ(hist[1].content, "hi");
    EXPECT_EQ(agent.get_session_info().id, "sess-restore");
    const auto result = agent.get_lua_context().execute(R"lua(
        assert(debug==nil and load==nil and alias==saved and saved.self==saved)
        assert(saved.binary=="a\0b" and saved.big==9007199254740993)
        inc()
        return get(),add(1)
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "[42,43]");
    const auto cache = agent.get_messages_cache();
    EXPECT_NE(cache.front().at("content").get<std::string>().find("Lua globals restored"),
              std::string::npos);

    fs::remove(db_path, ec);
}

TEST(AgentSession, LongSessionRestoresRecentContextAndFullTokenCount) {
    namespace fs = std::filesystem;
    const auto id = utils::generate_uuid_v4();
    const auto path = fs::temp_directory_path() / (id + ".db");
    {
        auto store = BrainStore::open(path.string(), false);
        SessionInfo session;
        session.id = id;
        session.model = "mock";
        session.params_json = "{}";
        store.ensureSession(session);
        Message msg{};
        msg.session_id = id;
        msg.created_at = msg.updated_at = "2024-01-01 00:00:00.000";
        msg.token_count = 1;
        msg.role = MessageRole::System;
        msg.content = "keep me";
        store.insertMessage(msg);
        msg.role = MessageRole::User;
        for (int i = 0; i < 520; ++i) {
            msg.id = 0;
            msg.content = std::to_string(i);
            store.insertMessage(msg);
        }
    }
    {
        app::Options opts;
        opts.db_path = path.string();
        opts.session_id_override = id;
        opts.restore_history = true;
        auto stats = std::make_shared<CounterStatsRecorder>();
        Agent agent(opts, nullptr, nullptr, nullptr, nullptr, stats);
        const auto &history = agent.get_history();
        ASSERT_EQ(history.size(), 512U);
        EXPECT_EQ(history.front().content, "keep me");
        EXPECT_EQ(history[history.size() - 2].content, "519");
        EXPECT_EQ(history.back().content, Agent::kLuaResetNotice);
        EXPECT_EQ(agent.get_messages_cache().size(), history.size());
        EXPECT_EQ(stats->totalTokens(), 521U);
    }
    {
        auto store = BrainStore::open(path.string(), false);
        EXPECT_EQ(store.loadMessages(id).size(), 522U);
    }
    fs::remove(path);
}

TEST(AgentSession, RecordsLuaResetOnceAcrossRepeatedRestores) {
    namespace fs = std::filesystem;
    const auto id = utils::generate_uuid_v4();
    const auto path = fs::temp_directory_path() / (id + ".db");
    app::Options opts;
    opts.db_path = path.string();
    opts.session_id_override = id;
    opts.restore_history = true;
    {
        auto store = BrainStore::open(path.string(), false);
        SessionInfo session;
        session.id = id;
        session.model = "mock";
        session.params_json = "{}";
        store.ensureSession(session);
        Message msg{};
        msg.session_id = id;
        msg.created_at = msg.updated_at = "2024-01-01 00:00:00.000";
        msg.role = MessageRole::System;
        msg.content = "sys";
        store.insertMessage(msg);
        store.saveLuaSnapshot(id, "corrupt");
    }
    for (int i = 0; i < 3; ++i) {
        Agent agent(opts, nullptr, nullptr, nullptr, nullptr, nullptr);
        const auto &history = agent.get_history();
        ASSERT_EQ(history.size(), 2U);
        EXPECT_EQ(history.back().role, MessageRole::System);
        EXPECT_EQ(history.back().content, Agent::kLuaResetNotice);
        const auto cache = agent.get_messages_cache();
        ASSERT_EQ(cache.size(), 2U);
        EXPECT_TRUE(cache.back().at("content").get<std::string>().starts_with(
            Agent::kLuaResetNotice));
    }
    {
        auto store = BrainStore::open(path.string(), false);
        EXPECT_EQ(store.loadMessages(id).size(), 2U);
    }
    fs::remove(path);
}
