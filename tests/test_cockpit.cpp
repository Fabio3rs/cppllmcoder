#include "../src/cockpit/commands.hpp"
#include "../src/cockpit/model.hpp"
#include "../src/cockpit/views.hpp"

#include "../src/cockpit/database.hpp"
#include "cockpit_agent_driver.hpp"
#include <array>
#include <ftxui/screen/screen.hpp>
#include <future>
#include <gtest/gtest.h>

TEST(Cockpit, RetryReplacesPartialResponseAndKeepsToolStatusInSync) {
    cockpit::Model model;
    auto &state = model.state;
    state.tools.emplace_back().name = "read";
    const std::array<AgentEvent, 5> events{
        EvToken{"main", "partial"}, EvRetry{"main", 1},
        EvToken{"main", "second"}, EvTurnComplete{"main", "second"},
        EvToolCall{"main", "read", "{}", false, "missing"}};
    model.applyEvents(events);

    ASSERT_EQ(state.conversation.size(), 2U);
    EXPECT_EQ(state.conversation.front().text, "second\n");
    EXPECT_TRUE(state.conversation.back().collapsible);
    EXPECT_EQ(state.tools.front().status, "failed");
    ASSERT_EQ(model.tool_entries.size(), 1U);
    EXPECT_EQ(model.tool_entries.front(), "read [failed]");
    EXPECT_EQ(model.log_entries.size(), 3U);
}

TEST(Cockpit, CommandsUpdateViewWithoutSubmittingChat) {
    cockpit::Model model;
    CockpitConsentProvider consent;
    CockpitAgentDriver driver(std::make_shared<AgentEventBus>());
    std::string sent;
    cockpit::Commands commands{model, consent,
                               [&](const std::string &message) {
                                   sent = message;
                                   return true;
                               },
                               driver, [] { return false; }};
    auto &state = model.state;
    state.input_value = "/logs";
    commands.submit();
    EXPECT_EQ(state.selected_tab, 5);
    EXPECT_TRUE(state.input_value.empty());
    state.input_value = "/mode agent";
    commands.submit();
    EXPECT_EQ(state.mode, AgentMode::Agent);
    EXPECT_TRUE(state.auto_approve);
    EXPECT_TRUE(commands.handleShortcut(ftxui::Event::Character('m')));
    EXPECT_EQ(state.mode, AgentMode::Yolo);
    state.input_value = "/mode guide";
    commands.submit();
    EXPECT_FALSE(state.auto_approve);
    state.input_value = "/mcp list";
    commands.submit();
#ifdef CPPLLMCODER_MCP
    EXPECT_EQ(state.tabs.at(static_cast<size_t>(state.selected_tab)), "MCP");
    model.rebuildMcp(
        {{"one", "/bin/server"}, {"two", "http://localhost/mcp?hidden"}});
    EXPECT_EQ(model.mcp_entries.size(), 2u);
    EXPECT_FALSE(model.mcp_entries.back().contains("hidden"));
    model.selected_mcp = 1;
    model.rebuildMcp({});
    EXPECT_EQ(model.selected_mcp, 0);
    std::string operation;
    commands.start_mcp = [&](const std::string &cmd) {
        operation = cmd;
        return false;
    };
    state.input_value = "/mcp restart one";
    commands.submit();
    EXPECT_EQ(operation, "restart one");
    EXPECT_EQ(state.input_value, "/mcp restart one");
#else
    EXPECT_TRUE(state.current_action.contains("ENABLE_MCP"));
#endif
    EXPECT_TRUE(sent.empty());
    state.input_value = "Olá";
    commands.submit();
    EXPECT_EQ(sent, "Olá");
}

TEST(Cockpit, ChatResumesScrollAndExpandsToolOutput) {
    CockpitState state;
    state.conversation.push_back(
        ChatItem{ChatRole::Tool, "read", "data", "main", true});
    auto chat = cockpit::chatTab(state);
    EXPECT_TRUE(chat->OnEvent(ftxui::Event::Home));
    EXPECT_FALSE(state.chat_auto_scroll);
    EXPECT_TRUE(chat->OnEvent(ftxui::Event::Return));
    EXPECT_TRUE(state.conversation.front().expanded);
    EXPECT_TRUE(chat->OnEvent(ftxui::Event::End));
    EXPECT_TRUE(state.chat_auto_scroll);
    EXPECT_FLOAT_EQ(state.chat_scroll_position, 1.0F);
}

TEST(Cockpit, MergedLogsSortedAndSelectionClamped) {
    cockpit::Model model;
    model.pushLog(LogKind::System, "latest");
    LogLine earlier{};
    earlier.text = "earlier";
    model.state.db_logs.push_back(earlier);
    model.state.selected_log = 42;
    model.rebuildLogs();
    ASSERT_EQ(model.merged_logs.size(), 2U);
    EXPECT_EQ(model.merged_logs.front().text, "earlier");
    EXPECT_EQ(model.state.selected_log, 1);
}

TEST(Cockpit, HelpCoversInspectorContent) {
    cockpit::Model model;
    model.state.selected_tab = 4;
    auto &tool = model.state.tools.emplace_back();
    tool.name = "read";
    tool.description = std::string(68, 'Z');
    auto root = cockpit::layout(model, cockpit::composer(model, [] {}),
                                [] { return false; });
    auto render = [&] {
        auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(160),
                                            ftxui::Dimension::Fixed(40));
        ftxui::Render(screen, root->Render());
        return screen.ToString();
    };
    EXPECT_TRUE(render().contains(tool.description));
    model.state.show_help = true;
    const auto help = render();
    EXPECT_TRUE(help.contains("Keyboard Shortcuts"));
    EXPECT_FALSE(help.contains(tool.description));
}

namespace {
class CockpitCommands : public ::testing::Test {
  protected:
    cockpit::Model model;
    CockpitState &state = model.state;
    CockpitAgentDriver driver{std::make_shared<AgentEventBus>()};
    CockpitConsentProvider consent{false, std::chrono::seconds(5)};
    cockpit::Commands commands{model, consent,
                               [](const auto &) {
                                   ADD_FAILURE()
                                       << "Local command reached the model";
                                   return false;
                               },
                               driver,
                               [this] {
                                   driver.request_stop();
                                   consent.cancelTurn();
                                   return true;
                               }};
    void submit(std::string text) {
        state.input_value = std::move(text);
        commands.submit();
    }
};
} // namespace

TEST_F(CockpitCommands, StatsInjectionAndInvalidInputStayLocal) {
    state.estimated_tokens = 123;
    auto &pointer = state.pointers.emplace_back();
    pointer.id = "P_42";
    pointer.source = "file.cpp:0x01";
    pointer.summary = "evidence";
    submit("/stats");
    EXPECT_TRUE(state.current_action.contains("123 tokens"));
    submit("/inject missing");
    submit("/mode invalid");
    submit("/typo");
    EXPECT_FALSE(driver.next_injection());
    submit("/inject P_42");
    EXPECT_EQ(driver.next_injection(),
              "Pointer P_42 (file.cpp:0x01)\nevidence");
    EXPECT_FALSE(driver.next_injection());
    EXPECT_FALSE(commands.handleShortcut(ftxui::Event::Tab));
    EXPECT_TRUE(commands.handleShortcut(ftxui::Event::F2));
    EXPECT_FALSE(state.show_inspector);
}

TEST_F(CockpitCommands, ApproveDenyAndStopReleaseTheWaitingTool) {
    for (const std::string command : {"/approve", "/deny", "/stop"}) {
        std::promise<std::string> request;
        consent.set_request_callback(
            [&](const auto &, const auto &id) { request.set_value(id); });
        auto result = std::async(std::launch::async,
                                 [&] { return consent.requestToolUse({}); });
        auto pending = request.get_future();
        ASSERT_EQ(pending.wait_for(std::chrono::seconds(3)),
                  std::future_status::ready);
        auto id = pending.get();
        state.approvals.emplace_back().action_id = id;
        submit(command);
        EXPECT_EQ(result.get().action, command == "/approve"
                                           ? ToolDecisionKind::Allow
                                           : ToolDecisionKind::Deny);
        EXPECT_TRUE(state.approvals.empty());
        EXPECT_FALSE(consent.resolve(id, {}));
        consent.set_request_callback({});
    }
    EXPECT_TRUE(driver.stop_requested());
    consent.set_auto_approve(true);
    EXPECT_EQ(consent.requestToolUse({}).action, ToolDecisionKind::Deny);
    consent.beginTurn();
    EXPECT_EQ(consent.requestToolUse({}).action, ToolDecisionKind::Allow);
}

TEST(Cockpit, ExpiredApprovalCannotBeAcceptedOrLoggedAsApproved) {
    cockpit::Model model;
    CockpitAgentDriver driver(std::make_shared<AgentEventBus>());
    CockpitConsentProvider consent(false, std::chrono::milliseconds::zero());
    cockpit::Commands commands{model, consent, {}, driver, {}};
    consent.set_request_callback([&](const auto &, const auto &id) {
        model.state.approvals.emplace_back().action_id = id;
    });
    EXPECT_EQ(consent.requestToolUse({}).action, ToolDecisionKind::Deny);
    ASSERT_EQ(model.state.approvals.size(), 1U);
    model.state.input_value = "/approve";
    commands.submit();
    EXPECT_TRUE(model.state.logs.empty());
    EXPECT_EQ(consent.requestToolUse({}).action, ToolDecisionKind::Deny);
    commands.discardExpiredApprovals();
    EXPECT_TRUE(model.state.approvals.empty());
}

TEST(Cockpit, SqliteTimeIsUtcAndMillisecondsArePadded) {
    using namespace std::chrono;
    const auto expected =
        sys_days{2024y / February / 29} + 13h + 42min + 1s + 7ms;
    EXPECT_EQ(parseSqliteTimestamp("2024-02-29 13:42:01.007"), expected);
    EXPECT_EQ(parseSqliteTimestamp("2024/02/29 13:42:01.007456"), expected);
    EXPECT_TRUE(timestampStr(expected).ends_with(".007"));
}

TEST(Cockpit, DatabaseUpdateDistinguishesEmptyResultsFromSkippedQueries) {
    cockpit::Model model;
    cockpit::DatabaseUpdate update;
    update.pointers.emplace().emplace_back().id = "p";
    update.tasks.emplace().push_back(std::make_shared<TaskNode>());
    model.applyDatabase(std::move(update));
    ASSERT_EQ(model.pointer_entries.size(), 1U);
    ASSERT_EQ(model.task_entries.size(), 1U);
    cockpit::DatabaseUpdate next;
    next.tasks.emplace();
    model.applyDatabase(std::move(next));
    EXPECT_EQ(model.pointer_entries.size(), 1U);
    EXPECT_TRUE(model.task_entries.empty());
    EXPECT_TRUE(model.state.flat_tasks.empty());
    model.applyDatabase(cockpit::readDatabase("", "", true));
    EXPECT_TRUE(model.pointer_entries.empty());
}

TEST(Cockpit, RetainsRecentLogsAndPreservesChatSelection) {
    cockpit::Model model;
    auto &state = model.state;
    state.conversation.resize(model.kMaxChatItems + 2);
    state.conversation[3].text = "selected";
    state.selected_chat = 3;
    model.trimChat();
    EXPECT_EQ(state.selected_chat, 1);
    EXPECT_EQ(state.conversation.at(1).text, "selected");
    EXPECT_EQ(state.conversation.size(), model.kMaxChatItems);
    for (std::size_t i = 0; i < model.kMaxLogs + 3; ++i)
        model.pushLog(LogKind::Agent, std::to_string(i));
    model.rebuildLogs();
    ASSERT_EQ(state.logs.size(), model.kMaxLogs);
    EXPECT_EQ(state.logs.front().text, "3");
}

TEST(Cockpit, TabReachesComposerWithoutChangingTabsAndEnterSubmits) {
    using ftxui::Event;
    cockpit::Model model;
    std::string sent;
    auto row = cockpit::composer(
        model, [&] { sent = std::exchange(model.state.input_value, {}); });
    auto root = cockpit::layout(model, row, [] { return false; });
    EXPECT_TRUE(root->OnEvent(Event::Tab));
    EXPECT_TRUE(root->OnEvent(Event::Tab));
    EXPECT_EQ(model.state.selected_tab, 0);
    EXPECT_TRUE(root->OnEvent(Event::Character('a')));
    EXPECT_TRUE(root->OnEvent(Event::Return));
    EXPECT_EQ(sent, "a");
    model.multiline = true;
    EXPECT_TRUE(root->OnEvent(Event::Return));
    EXPECT_EQ(model.state.input_value, "\n");
    EXPECT_TRUE(root->OnEvent(Event::TabReverse));
    EXPECT_TRUE(root->OnEvent(Event::TabReverse));
    EXPECT_EQ(model.state.selected_tab, 0);
}

TEST(Cockpit, CorrelatesMessagesInferencesAndToolResultsAcrossTurns) {
    cockpit::Model model;
    const std::vector<AgentEvent> events{
        EvMessageConsumed{"main", 1, 10, "first"},
        EvInferenceStarted{"main", 1, 1},
        EvToken{"main", "return 42"},
        EvTurnComplete{"main", "return 42"},
        EvToolCall{"main", "lua", "", true, "42"},
        EvMessageConsumed{"main", 1, 11, "explain"},
        EvInferenceStarted{"main", 1, 2},
        EvTurnComplete{"main", "answer without deltas"},
        EvRuntimeTurnEnded{"main", 1, false, ""},
        EvMessageConsumed{"main", 2, 12, "next"},
        EvInferenceStarted{"main", 2, 1},
        EvToken{"main", "partial"},
        EvRetry{"main", 1},
        EvToken{"main", "final"},
        EvTurnComplete{"main", "final"},
        EvRuntimeTurnEnded{"main", 2, false, ""}};
    model.applyEvents(events);
    const auto &chat = model.state.conversation;
    ASSERT_EQ(chat.size(), 7U);
    EXPECT_EQ(chat[1].text, "return 42\n");
    EXPECT_EQ(chat[2].turn_id, 1U);
    EXPECT_EQ(chat[2].inference_id, 1U);
    EXPECT_EQ(chat[3].message_id, 11U);
    EXPECT_EQ(chat[4].text, "answer without deltas\n");
    EXPECT_EQ(chat[4].inference_id, 2U);
    EXPECT_EQ(chat[6].text, "final\n");
    EXPECT_EQ(chat[6].turn_id, 2U);
}
