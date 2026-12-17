#include "commands.hpp"
#include "agent_runtime.hpp"
#include "model.hpp"
#include <algorithm>
#include <format>
#include <utility>

namespace cockpit {

using ftxui::Event;

void Commands::setMode(AgentMode mode) {
    auto &cockpit = model.state;
    cockpit.mode = mode;
    cockpit.auto_approve =
        (cockpit.mode == AgentMode::Agent || cockpit.mode == AgentMode::Yolo);
    consent.set_auto_approve(cockpit.auto_approve);
}

void Commands::submit() {
    auto &cockpit = model.state;
    const auto submitted = std::exchange(cockpit.input_value, {});
    if (submitted.empty()) {
        return;
    }
    if (submitted == "/approve" || submitted == "/deny") {
        decideNext(submitted == "/approve");
    } else if (submitted == "/stop") {
        cockpit.current_action =
            stop_turn() ? "Stopping agent..." : "No active turn";
        discardExpiredApprovals();
    } else if (runtime && (submitted == "/status" || submitted == "/queue")) {
        auto status = runtime->snapshot();
        cockpit.current_action =
            std::format("{} · turn {} · inference {} · {} queued",
                        activityName(status.activity), status.turn_id,
                        status.inference_id, status.pending);
        if (submitted == "/queue") {
            for (const auto &msg : runtime->pending())
                model.pushLog(LogKind::Agent,
                              std::format("#{} {}", msg.id, msg.content));
            model.rebuildLogs();
            cockpit.selected_tab = 5;
        }
    } else if (runtime && (submitted.starts_with("/queue ") ||
                           submitted.starts_with("/interrupt "))) {
        const auto mode = submitted.starts_with("/queue ")
                              ? DeliveryMode::Enqueue
                              : DeliveryMode::Interrupt;
        if (!runtime->sendMessage(submitted.substr(submitted.find(' ') + 1),
                                  mode))
            cockpit.input_value = submitted;
    } else if (submitted == "/stats") {
        cockpit.current_action = std::format(
            "{} tokens, {} tasks, {} pointers, {} pending approvals",
            cockpit.estimated_tokens, cockpit.flat_tasks.size(),
            cockpit.pointers.size(), cockpit.approvals.size());
    } else if (submitted.starts_with("/inject ")) {
        injectPointer(std::string_view(submitted).substr(8));
    } else if (submitted == "/help") {
        cockpit.show_help = true;
    } else if (submitted == "/tasks") {
        cockpit.selected_tab = 1;
        cockpit.current_action = "Tasks tab";
    } else if (submitted == "/pointers") {
        cockpit.selected_tab = 2;
        cockpit.current_action = "Pointers tab";
    } else if (submitted == "/diff") {
        cockpit.selected_tab = 3;
        cockpit.current_action = "Diff tab";
        model.reloadDiff();
    } else if (submitted == "/mcp" || submitted.starts_with("/mcp ")) {
#ifdef CPPLLMCODER_MCP
        cockpit.selected_tab = 7;
        if (submitted == "/mcp" || submitted == "/mcp list") {
            cockpit.current_action = "MCP servers";
        } else if (!start_mcp || !start_mcp(submitted.substr(5))) {
            cockpit.input_value = submitted;
        }
#else
        cockpit.current_action = "Rebuild with ENABLE_MCP=ON";
#endif
    } else if (submitted == "/tools") {
        cockpit.selected_tab = 4;
        cockpit.current_action = "Tools tab";
    } else if (submitted == "/logs") {
        cockpit.selected_tab = 5;
        cockpit.current_action = "Logs tab";
    } else if (submitted == "/review") {
        cockpit.selected_tab = 6;
        cockpit.current_action = "Review tab";
    } else if (submitted == "/mode ask") {
        setMode(AgentMode::Ask);
    } else if (submitted == "/mode guide") {
        setMode(AgentMode::Guide);
    } else if (submitted == "/mode agent") {
        setMode(AgentMode::Agent);
    } else if (submitted == "/mode yolo") {
        setMode(AgentMode::Yolo);
    } else if (submitted.starts_with('/')) {
        cockpit.current_action = "Invalid command or arguments. See /help";
    } else if (!start_turn(submitted)) {
        cockpit.input_value = submitted;
    }
    cockpit.chat_auto_scroll = true;
}

void Commands::injectPointer(std::string_view id) {
    auto &state = model.state;
    auto it = std::ranges::find(state.pointers, id, &PointerItem::id);
    if (id.empty() || it == state.pointers.end()) {
        state.current_action = "Unknown pointer. See /pointers";
        return;
    }
    driver.inject(
        std::format("Pointer {} ({})\n{}", it->id, it->source, it->summary));
    state.current_action =
        "Queued pointer " + it->id + " for the next model request";
}

void Commands::discardExpiredApprovals() {
    const auto pending = consent.pending_approval_id();
    std::erase_if(model.state.approvals, [&](const ApprovalItem &item) {
        return item.action_id.starts_with("consent-") &&
               item.action_id != pending;
    });
}

void Commands::decideNext(bool allow) {
    auto &cockpit = model.state;
    if (cockpit.approvals.empty()) {
        cockpit.current_action = "No pending approvals";
        return;
    }
    auto approval = std::move(cockpit.approvals.front());
    cockpit.approvals.erase(cockpit.approvals.begin());
    if (approval.action_id.starts_with("consent-")) {
        if (!consent.resolve(approval.action_id,
                             ToolDecision{allow ? ToolDecisionKind::Allow
                                                : ToolDecisionKind::Deny,
                                          allow ? "approved by operator"
                                                : "denied by operator",
                                          {}})) {
            cockpit.current_action = "Approval expired";
            return;
        }
        cockpit.current_action =
            (allow ? "Tool approved: " : "Tool denied: ") + approval.title;
        model.pushLog(LogKind::Agent, cockpit.current_action);
        model.rebuildLogs();
    }
}

bool Commands::handleShortcut(const Event &event) {
    auto &cockpit = model.state;
    if (event == Event::Escape && cockpit.show_help) {
        cockpit.show_help = false;
        return true;
    }
    if (event == Event::F1 || event == Event::Character('?')) {
        cockpit.show_help = !cockpit.show_help;
        return true;
    }
    if (event == Event::F2) {
        cockpit.show_inspector = !cockpit.show_inspector;
        return true;
    }
    if (event == Event::Character('a')) {
        decideNext(true);
        return true;
    }
    if (event == Event::Character('m')) {
        switch (cockpit.mode) {
        case AgentMode::Ask:
            setMode(AgentMode::Guide);
            break;
        case AgentMode::Guide:
            setMode(AgentMode::Agent);
            break;
        case AgentMode::Agent:
            setMode(AgentMode::Yolo);
            break;
        case AgentMode::Yolo:
            setMode(AgentMode::Ask);
            break;
        }
        cockpit.current_action =
            "Mode changed to " + modeToString(cockpit.mode);
        return true;
    }
    return false;
}

} // namespace cockpit
