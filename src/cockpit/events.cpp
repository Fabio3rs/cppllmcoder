#include "model.hpp"
#include <algorithm>
#include <variant>

namespace cockpit {
template <class... Ts> struct Overloaded : Ts... {
    using Ts::operator()...;
};

void Model::applyEvents(std::span<const AgentEvent> events) {
    const auto previous_count = state.logs.size();
    for (const auto &ev : events) {
        std::visit(
            Overloaded{
                [&](const EvToken &tok) {
                    if (state.conversation.empty() ||
                        state.conversation.back().role != ChatRole::Assistant) {
                        ChatItem item{};
                        item.role = ChatRole::Assistant;
                        item.agent_id = tok.agent_id;
                        state.conversation.push_back(std::move(item));
                    }
                    state.conversation.back().agent_id = tok.agent_id;
                    state.conversation.back().text += tok.text;
                    state.current_action = "Streaming response...";
                    state.selected_chat =
                        static_cast<int>(state.conversation.size() - 1);
                },
                [&](const EvTurnComplete &done) {
                    if (!state.conversation.empty()) {
                        state.conversation.back().text += "\n";
                    }
                    state.current_action = "Turn complete";
                    pushLog(LogKind::LLM,
                            "Agent turn complete (" + done.agent_id + ")");
                },
                [&](const EvToolCall &tool) {
                    ChatItem item{};
                    item.role = ChatRole::Tool;
                    item.title = "[" + tool.tool_name + "] " +
                                 (tool.success ? "✓" : "✗") + " " +
                                 std::to_string(tool.summary.size()) + " bytes";
                    item.text = tool.summary;
                    item.collapsible = true;
                    item.expanded = false;
                    item.preview_len = 200;
                    state.conversation.push_back(std::move(item));
                    pushLog(
                        LogKind::Tool,
                        tool.agent_id + " tool " + tool.tool_name +
                            " success=" + (tool.success ? "true" : "false") +
                            " " + tool.summary);
                    if (auto it = std::ranges::find(state.tools, tool.tool_name,
                                                    &ToolItem::name);
                        it != state.tools.end()) {
                        it->status = tool.success ? "ready" : "failed";
                        rebuildTools();
                    }
                },
                [&](const EvRetry &retry) {
                    clearRetryTarget(state.conversation, retry.agent_id,
                                     &state.selected_chat);
                    state.current_action = "Retrying (attempt " +
                                           std::to_string(retry.attempt) + ")…";
                    pushLog(LogKind::LLM, "Retry attempt " +
                                              std::to_string(retry.attempt) +
                                              " for agent " + retry.agent_id);
                },
                [&](const EvSubAgentFeedback &feedback) {
                    state.current_action =
                        "Sub-agent feedback from " + feedback.agent_id;
                    ChatItem item{};
                    item.role = ChatRole::Assistant;
                    item.agent_id = feedback.agent_id;
                    item.title = feedback.parent_id.empty()
                                     ? "[subagent]"
                                     : "[subagent -> parent]";
                    item.text = feedback.text;
                    item.collapsible = true;
                    item.expanded = false;
                    item.preview_len = 240;
                    state.conversation.push_back(std::move(item));
                    pushLog(LogKind::Agent,
                            "Sub-agent feedback from " + feedback.agent_id +
                                (feedback.parent_id.empty()
                                     ? ""
                                     : " to parent " + feedback.parent_id));
                },
                [&](const EvAgentFinished &fin) {
                    state.current_action = "Agent finished: " + fin.agent_id;

                    pushLog(LogKind::Agent, "Agent finished: " + fin.agent_id);
                },
                [&](const EvAgentError &err) {
                    state.current_action = "Agent error: " + err.error;

                    pushLog(LogKind::Error, "Agent error: " + err.error);
                }},
            ev);
    }

    trimChat();
    if (state.logs.size() != previous_count)
        rebuildLogs();
}

} // namespace cockpit
