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
                [&](const EvRuntimeChanged &) {},
                [&](const EvMessageConsumed &msg) {
                    ChatItem item{ChatRole::User, "", msg.content,
                                  msg.agent_id};
                    item.turn_id = msg.turn_id;
                    item.message_id = msg.message_id;
                    state.conversation.push_back(std::move(item));
                    state.selected_chat =
                        static_cast<int>(state.conversation.size()) - 1;
                },
                [&](const EvInferenceStarted &start) {
                    ChatItem item{ChatRole::Assistant, "", "", start.agent_id};
                    item.turn_id = start.turn_id;
                    item.inference_id = start.inference_id;
                    state.conversation.push_back(std::move(item));
                    state.current_action = "Generating...";
                },
                [&](const EvRuntimeTurnEnded &end) {
                    state.current_action = end.cancelled ? "Turn cancelled"
                                           : end.error.empty()
                                               ? "Turn complete"
                                               : "Agent error: " + end.error;
                    pushLog(end.error.empty() ? LogKind::Agent : LogKind::Error,
                            state.current_action);
                },
                [&](const EvToken &tok) {
                    auto index = findLatestConversationIndexForAgent(
                        state.conversation, tok.agent_id);
                    if (index < 0 ||
                        state.conversation[static_cast<size_t>(index)]
                            .collapsible) {
                        state.conversation.push_back(
                            {ChatRole::Assistant, "", "", tok.agent_id});
                        index = static_cast<int>(state.conversation.size()) - 1;
                    }
                    state.conversation[static_cast<size_t>(index)].text +=
                        tok.text;
                    state.current_action = "Streaming response...";
                    state.selected_chat = index;
                },
                [&](const EvTurnComplete &done) {
                    auto index = findLatestConversationIndexForAgent(
                        state.conversation, done.agent_id);
                    if (index >= 0) {
                        auto &text =
                            state.conversation[static_cast<size_t>(index)].text;
                        if (text.empty())
                            text = done.full_response;
                        text += "\n";
                    }
                    state.current_action = "Inference complete";
                    pushLog(LogKind::LLM,
                            "Inference complete (" + done.agent_id + ")");
                },
                [&](const EvToolCall &tool) {
                    ChatItem item{};
                    item.role = ChatRole::Tool;
                    item.agent_id = tool.agent_id;
                    const auto index = findLatestConversationIndexForAgent(
                        state.conversation, tool.agent_id);
                    if (index >= 0) {
                        const auto &source =
                            state.conversation[static_cast<size_t>(index)];
                        item.turn_id = source.turn_id;
                        item.inference_id = source.inference_id;
                    }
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
