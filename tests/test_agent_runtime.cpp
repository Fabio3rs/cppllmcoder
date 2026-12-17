#include "agent_runtime.hpp"
#include "cockpit_consent.hpp"
#include "lua_context.hpp"

#include <gtest/gtest.h>
#include <set>

using namespace std::chrono_literals;

TEST(BlockingQueue, MultipleProducersCloseAndDrain) {
    BlockingQueue<int> queue;
    std::vector<std::jthread> producers;
    for (int p = 0; p < 8; ++p)
        producers.emplace_back([&, p] {
            for (int i = 0; i < 500; ++i)
                EXPECT_TRUE(queue.post(500 * p + i));
        });
    producers.clear();
    queue.close();
    EXPECT_FALSE(queue.post(1));
    EXPECT_EQ(queue.size(), 4000U);
    std::set<int> received;
    while (auto item = queue.wait_next())
        EXPECT_TRUE(received.insert(*item).second);
    EXPECT_EQ(received.size(), 4000U);
    EXPECT_TRUE(queue.empty());
}

TEST(BlockingQueue, StopDoesNotConsumePendingMessages) {
    BlockingQueue<int> queue;
    std::jthread waiter(
        [&](std::stop_token stop) { EXPECT_FALSE(queue.wait_next(stop)); });
    auto token = waiter.get_stop_token();
    waiter.request_stop();
    waiter.join();
    queue.post(1);
    queue.post(2);
    EXPECT_FALSE(queue.wait_next(token));
    EXPECT_EQ(queue.try_pop(), 1);
    EXPECT_EQ(queue.drain(), (std::vector<int>{2}));
}

TEST(AgentRuntime, InjectBetweenInferencesAndWakeAfterFinalReply) {
    auto bus = std::make_shared<AgentEventBus>();
    std::promise<void> entered, release, finished;
    std::vector<std::string> seen;
    std::vector<std::thread::id> threads;
    AgentRuntime runtime(bus, "main",
                         [&](std::string_view input, IAgentDriver &driver) {
                             threads.push_back(std::this_thread::get_id());
                             seen.emplace_back(input);
                             if (input == "first") {
                                 entered.set_value();
                                 release.get_future().wait();
                                 while (auto msg = driver.next_injection())
                                     seen.push_back(*msg);
                             } else if (input == "last") {
                                 finished.set_value();
                             }
                         });
    EXPECT_TRUE(runtime.sendMessage("first"));
    EXPECT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
    EXPECT_TRUE(runtime.sendMessage("second", DeliveryMode::Enqueue));
    EXPECT_TRUE(runtime.sendMessage("context"));
    EXPECT_EQ(runtime.snapshot().pending, 2U);
    EXPECT_FALSE(runtime.administer([] {}));
    release.set_value();
    EXPECT_TRUE(runtime.sendMessage("last", DeliveryMode::Enqueue));
    EXPECT_EQ(finished.get_future().wait_for(5s), std::future_status::ready);
    runtime.requestShutdown();
    runtime.requestShutdown();
    runtime.join();
    EXPECT_FALSE(runtime.sendMessage("closed"));
    EXPECT_EQ(runtime.snapshot().state, RuntimeState::Stopped);
    EXPECT_EQ(seen,
              (std::vector<std::string>{"first", "context", "second", "last"}));
    ASSERT_EQ(threads.size(), 3U);
    EXPECT_EQ(threads.front(), threads.back());
    std::vector<std::uint64_t> turns;
    for (const auto &ev : bus->drain())
        if (auto *msg = std::get_if<EvMessageConsumed>(&ev))
            turns.push_back(msg->turn_id);
    EXPECT_EQ(turns, (std::vector<std::uint64_t>{1, 1, 2, 3}));
}

TEST(AgentRuntime, InterruptUnblocksApprovalAndPreservesQueuedTurn) {
    CockpitConsentProvider consent(false, 5s);
    std::promise<void> entered, finished;
    consent.set_request_callback(
        [&](const auto &, const auto &) { entered.set_value(); });
    auto bus = std::make_shared<AgentEventBus>();
    std::vector<std::string> inputs;
    AgentRuntime runtime(
        bus, "main", [&](std::string_view input, IAgentDriver &driver) {
            inputs.emplace_back(input);
            EXPECT_FALSE(driver.stop_requested());
            consent.beginTurn();
            std::stop_callback cancel(driver.turnToken(),
                                      [&] { consent.cancelTurn(); });
            if (input == "approve") {
                driver.on_activity(AgentActivity::WaitingForApproval, "test");
                ToolInvocationContext ctx{};
                EXPECT_EQ(consent.requestToolUse(ctx).action,
                          ToolDecisionKind::Deny);
                EXPECT_TRUE(driver.stop_requested());
                EXPECT_FALSE(driver.next_injection());
            } else if (input == "later") {
                finished.set_value();
            }
        });
    runtime.sendMessage("approve");
    EXPECT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
    EXPECT_EQ(runtime.snapshot().activity, AgentActivity::WaitingForApproval);
    runtime.sendMessage("later", DeliveryMode::Enqueue);
    runtime.sendMessage("now", DeliveryMode::Interrupt);
    EXPECT_EQ(finished.get_future().wait_for(5s), std::future_status::ready);
    runtime.requestShutdown();
    runtime.join();
    EXPECT_EQ(inputs, (std::vector<std::string>{"approve", "now", "later"}));
    EXPECT_FALSE(consent.pending_approval_id());
}

TEST(AgentRuntime, AdministrationIsExclusiveAndAcceptsQueuedChat) {
    std::promise<void> entered, release, finished;
    std::thread::id admin;
    AgentRuntime runtime(std::make_shared<AgentEventBus>(), "main",
                         [&](std::string_view, IAgentDriver &) {
                             EXPECT_EQ(std::this_thread::get_id(), admin);
                             finished.set_value();
                         });
    ASSERT_TRUE(runtime.administer([&] {
        admin = std::this_thread::get_id();
        entered.set_value();
        release.get_future().wait();
    }));
    EXPECT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
    EXPECT_FALSE(runtime.stopTurn());
    EXPECT_FALSE(runtime.administer([] {}));
    EXPECT_EQ(runtime.snapshot().activity, AgentActivity::UpdatingMcp);
    EXPECT_TRUE(runtime.sendMessage("pending"));
    EXPECT_EQ(runtime.pending().size(), 1U);
    release.set_value();
    EXPECT_EQ(finished.get_future().wait_for(5s), std::future_status::ready);
}

TEST(AgentRuntime, ManagerOwnsPersistentAgentAndStopsIdleWorker) {
    auto bus = std::make_shared<AgentEventBus>();
    std::promise<std::string> input;
    auto runtime = std::make_shared<AgentRuntime>(
        bus, "child", [&](std::string_view msg, IAgentDriver &) {
            input.set_value(std::string(msg));
        });
    {
        AgentManager manager(bus);
        auto handle = manager.attach(runtime, "parent");
        ASSERT_TRUE(manager.park_agent("child", "waiting"));
        EXPECT_EQ(manager.waiting_reason("child"), "waiting");
        EXPECT_TRUE(manager.inject_into("child", "hello"));
        auto result = input.get_future();
        ASSERT_EQ(result.wait_for(5s), std::future_status::ready);
        EXPECT_EQ(result.get(), "hello");
        EXPECT_FALSE(manager.waiting_reason("child"));
        EXPECT_FALSE(handle.is_done());
        EXPECT_EQ(manager.children_of("parent"),
                  std::vector<std::string>{"child"});
    }
    EXPECT_EQ(runtime->snapshot().state, RuntimeState::Stopped);
    EXPECT_FALSE(runtime->sendMessage("late"));
}

TEST(AgentRuntime, StopLuaLoopAndReuseGlobals) {
    auto bus = std::make_shared<AgentEventBus>();
    LuaContext lua;
    std::promise<void> running, finished;
    AgentRuntime runtime(
        bus, "main", [&](std::string_view input, IAgentDriver &driver) {
            if (input == "loop") {
                int checks = 0;
                auto result =
                    lua.execute("saved=41; while true do pcall(function() "
                                "while true do end end) end",
                                [&] {
                                    if (++checks == 2)
                                        running.set_value();
                                    return driver.stop_requested();
                                });
                ASSERT_FALSE(result);
                EXPECT_EQ(result.error(), "turn cancelled");
            } else {
                EXPECT_FALSE(driver.stop_requested());
                EXPECT_EQ(lua.execute("return saved+1").value(), "42");
                finished.set_value();
            }
        });
    runtime.sendMessage("loop");
    EXPECT_EQ(running.get_future().wait_for(5s), std::future_status::ready);
    runtime.sendMessage("next");
    EXPECT_TRUE(runtime.stopTurn());
    EXPECT_EQ(finished.get_future().wait_for(5s), std::future_status::ready);
}

TEST(AgentRuntime, LuaCancellationSurvivesErrorHandlers) {
    LuaContext lua;
    int checks = 0;
    auto result = lua.execute(R"(
        while true do
            xpcall(function() while true do end end, function() return "caught" end)
        end
    )",
                              [&] { return ++checks > 2; });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), "turn cancelled");
    EXPECT_EQ(lua.execute("return 7").value(), "7");
}

TEST(AgentRuntime, ShutdownDuringCallbackAllowsSnapshotAndRejectsWork) {
    auto bus = std::make_shared<AgentEventBus>();
    std::promise<void> entered, cancelled;
    AgentRuntime runtime(
        bus, "main", [&](std::string_view, IAgentDriver &driver) {
            auto done = cancelled.get_future();
            std::stop_callback callback(driver.turnToken(), [&] {
                EXPECT_EQ(runtime.snapshot().state, RuntimeState::Stopping);
                EXPECT_FALSE(runtime.sendMessage("late"));
                cancelled.set_value();
            });
            entered.set_value();
            EXPECT_EQ(done.wait_for(5s), std::future_status::ready);
        });
    runtime.sendMessage("start");
    ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
    runtime.requestShutdown();
    runtime.join();
    EXPECT_TRUE(runtime.completion().valid());
}

TEST(AgentRuntime, ConcurrentSendersDuringTurnTransitionsLoseNoMessages) {
    auto bus = std::make_shared<AgentEventBus>();
    std::set<std::string> received;
    std::promise<void> complete;
    AgentRuntime runtime(bus, "main",
                         [&](std::string_view input, IAgentDriver &driver) {
                             EXPECT_TRUE(received.emplace(input).second);
                             while (auto msg = driver.next_injection())
                                 EXPECT_TRUE(received.insert(*msg).second);
                             if (received.size() == 400)
                                 complete.set_value();
                         });
    std::vector<std::jthread> producers;
    for (int i = 0; i < 4; ++i)
        producers.emplace_back([&, i] {
            for (int j = 0; j < 100; ++j)
                EXPECT_TRUE(runtime.sendMessage(std::to_string(i * 100 + j)));
        });
    producers.clear();
    EXPECT_EQ(complete.get_future().wait_for(5s), std::future_status::ready);
    runtime.requestShutdown();
    runtime.join();
    EXPECT_EQ(received.size(), 400U);
    EXPECT_EQ(runtime.snapshot().pending, 0U);
}
