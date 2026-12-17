#include "model.hpp"
#include "views.hpp"
#include <algorithm>
#include <format>
#include <ftxui/component/event.hpp>
#include <utility>

namespace cockpit {
using namespace ftxui;

static Element headerBar(const CockpitState &state) {
    return hbox(Elements{text("   CPP-LLM-CODER ") | bold | color(Color::Cyan),
                         text(" mission: ") | dim, text(state.mission) | flex,
                         text(" mode ") | dim,
                         text(" " + modeToString(state.mode) + " ") | bold |
                             color(modeToColor(state.mode)),
                         text(" ")}) |
           border;
}

static Element contextBar(const CockpitState &state) {
    return hbox(Elements{
               text(" model: " + state.model + " ") | color(Color::Green),
               separatorEmpty(), text(" ws: " + state.workspace + " ") | dim,
               separatorEmpty(), text(" branch: " + state.branch + " ") | dim,
               separatorEmpty(),
               text(" session: " + state.session_id.substr(0, 12) + " ") | dim,
               separatorEmpty(),
               text(" tokens: " + std::to_string(state.estimated_tokens) +
                    " ") |
                   dim,
               separatorEmpty(),
               text(" sandbox: " +
                    std::string(state.sandbox_enabled ? "ON" : "OFF") + " ") |
                   color(state.sandbox_enabled ? Color::Green : Color::Red),
               separatorEmpty(),
               text(" auto-approve: " +
                    std::string(state.auto_approve ? "ON" : "OFF") + " ") |
                   color(state.auto_approve ? Color::Red : Color::Yellow)}) |
           border;
}

static Element inspectorPanel(const CockpitState &state,
                              const std::vector<LogLine> &merged_logs) {
    Elements lines;
    lines.push_back(text("Inspector") | bold | color(Color::Cyan));

    if (state.selected_tab == 1 && !state.flat_tasks.empty() &&
        state.selected_task < static_cast<int>(state.flat_tasks.size())) {
        auto &task = state.flat_tasks[static_cast<size_t>(state.selected_task)];
        lines.push_back(separator());
        lines.push_back(text("Task: " + task->id) | bold);
        lines.push_back(text("Title: " + task->title));
        lines.push_back(text("Status: " + task->status) |
                        color(statusColor(task->status)));
        lines.push_back(text("Owner: " + task->owner));
        lines.push_back(
            text("Children: " + std::to_string(task->children.size())));
        if (!task->summary.empty()) {
            lines.push_back(separator());
            lines.push_back(paragraph(task->summary));
        }
    } else if (state.selected_tab == 2 && !state.pointers.empty() &&
               state.selected_pointer <
                   static_cast<int>(state.pointers.size())) {
        auto &ptr = state.pointers[static_cast<size_t>(state.selected_pointer)];
        lines.push_back(separator());
        lines.push_back(text("Pointer: " + ptr.id) | bold |
                        color(Color::Yellow));
        lines.push_back(text("Source: " + ptr.source));
        lines.push_back(paragraph(ptr.summary));
    } else if (state.selected_tab == 4 && !state.tools.empty() &&
               state.selected_tool < static_cast<int>(state.tools.size())) {
        auto &tool = state.tools[static_cast<size_t>(state.selected_tool)];
        lines.push_back(separator());
        lines.push_back(text("Tool: " + tool.name) | bold);
        lines.push_back(text("Status: " + tool.status) |
                        color(statusColor(tool.status)));
        lines.push_back(paragraph(tool.description));
    } else if (state.selected_tab == 5 && !merged_logs.empty() &&
               state.selected_log < static_cast<int>(merged_logs.size())) {
        auto &log = merged_logs[static_cast<size_t>(state.selected_log)];
        lines.push_back(separator());
        lines.push_back(text("Log Entry") | bold);
        lines.push_back(text("Kind: " + logKindLabel(log.kind)) |
                        color(logColor(log.kind)));
        lines.push_back(paragraph(log.text));
    }

    if (!state.approvals.empty()) {
        lines.push_back(separator());
        lines.push_back(text("Pending Approvals (" +
                             std::to_string(state.approvals.size()) + ")") |
                        bold | color(Color::YellowLight));
        for (size_t i = 0; i < std::min<size_t>(state.approvals.size(), 5);
             ++i) {
            const auto &a = state.approvals[i];
            lines.push_back(text(" " + a.action_id + " " + a.title));
        }
    }

    const auto &vm = state.lua_stats;
    if (vm.interval > 0) {
        lines.push_back(separator());
        lines.push_back(
            text(vm.running ? "Lua VM · running" : "Lua VM · last block") |
            bold | color(Color::Cyan));
        const auto instructions =
            vm.interval == 1       ? std::to_string(vm.instructions)
            : vm.instructions == 0 ? std::format("<{}", vm.interval)
                                   : std::format("~{}", vm.instructions);
        lines.push_back(text(std::format("Instructions {} (step {})",
                                         instructions, vm.interval)));
        lines.push_back(text(std::format("{:.2f} M instructions/s",
                                         vm.instructionsPerSecond() / 1e6)));
        lines.push_back(
            text(std::format("Heap {} KiB · peak {} KiB", vm.memory / 1024,
                             vm.peak_memory / 1024)));
        lines.push_back(
            text(std::format("Released {} KiB", vm.released_bytes / 1024)));
        lines.push_back(text(std::format(
            "Elapsed {:.2f} ms", static_cast<double>(vm.elapsed_us) / 1000)));
        lines.push_back(
            text(std::format("Tools {} · {:.2f} ms", vm.tool_calls,
                             static_cast<double>(vm.tool_us) / 1000)));
    }

    lines.push_back(separator());
    lines.push_back(text("Current Action") | bold | color(Color::Yellow));
    lines.push_back(paragraph(state.current_action));
    return window(text(" Inspector "),
                  vbox(std::move(lines)) | size(WIDTH, GREATER_THAN, 32));
}

Component layout(Model &model, Component composer_row,
                 std::function<bool()> is_busy) {
    auto &cockpit = model.state;
    auto &tab_labels = cockpit.tabs;
    auto tabs_component = Toggle(&tab_labels, &cockpit.selected_tab);
    auto content = contentTabs(model);
    Component content_with_inspector = Renderer(content, [&model, &cockpit,
                                                          content] {
        Element main_el = content->Render() | flex;
        if (cockpit.show_inspector) {
            return hbox(Elements{main_el,
                                 inspectorPanel(cockpit, model.merged_logs)}) |
                   flex;
        }
        return main_el;
    });
    Component root = Container::Vertical(
        {tabs_component, content_with_inspector, composer_row});

    // Toggle and Menu normally consume Tab to change their selected item.
    // Keep selection on the arrow keys and cycle focus between the panels.
    auto navigation =
        CatchEvent(root, [root, tabs_component, content_with_inspector,
                          composer_row](Event event) {
            if (event != Event::Tab && event != Event::TabReverse)
                return false;
            const bool forward = event == Event::Tab;
            auto current = root->ActiveChild();
            if (current == tabs_component) {
                (forward && content_with_inspector->Focusable()
                     ? content_with_inspector
                     : composer_row)
                    ->TakeFocus();
            } else if (current == composer_row) {
                (!forward && content_with_inspector->Focusable()
                     ? content_with_inspector
                     : tabs_component)
                    ->TakeFocus();
            } else {
                (forward ? composer_row : tabs_component)->TakeFocus();
            }
            return true;
        });
    return Renderer(navigation, [&cockpit, &tab_labels, tabs_component,
                                 content_with_inspector, composer_row,
                                 is_busy] {
        const bool busy = is_busy();
        Element header = headerBar(cockpit);
        Element context = contextBar(cockpit);
        Element tabs = tabs_component->Render() | border;
        Element status_line =
            hbox({
                text(busy ? " ◉ " : " ○ ") |
                    color(busy ? Color::Yellow : Color::Green),
                text(cockpit.runtime_status) | dim,
                paragraph(cockpit.current_action) | flex,
                text(" ptrs:" + std::to_string(cockpit.pointers.size())) | dim,
                text(" "),
                text(" tools:" + std::to_string(cockpit.tools.size())) | dim,
                text(" "),
                text(" tokens:" + std::to_string(cockpit.estimated_tokens)) |
                    dim,
                text(" "),
                text(" pending:" + std::to_string(cockpit.approvals.size())) |
                    color(cockpit.approvals.empty() ? Color::GrayDark
                                                    : Color::YellowLight),
                text(" "),
                text(" focus: " +
                     tab_labels[static_cast<size_t>(cockpit.selected_tab)]) |
                    dim,
            }) |
            border;
        Element body = vbox(Elements{header, context, tabs,
                                     content_with_inspector->Render(),
                                     status_line, composer_row->Render()});
        if (!cockpit.show_help) {
            return body;
        }
        Elements help_lines = {
            text("── Keyboard Shortcuts ──") | bold | color(Color::Cyan),
            text("  m          Cycle mode (Ask→Guide→Agent→Yolo)"),
            text("  a          Approve next pending action"),
            text("  F2         Toggle inspector panel"),
            text("  F1 / ?     Toggle this help"),
            text("  Esc        Close help / cancel"),
            text(""),
            text("── Navigation ──") | bold | color(Color::Cyan),
            text("  Tab/Shift+Tab    Move focus between components"),
            text("  Arrow keys       Navigate lists / chat items"),
            text("  Space/Enter      Toggle expand/collapse"),
            text("  PageUp/Down      Scroll chat / logs"),
            text("  Home/End         Jump to top / resume auto-scroll"),
            text(""),
            text("── Slash Commands ──") | bold | color(Color::Cyan),
            text("  /queue [message] /interrupt <message> /status"),
            text("  /help /mode /approve /deny /inject <id> /stop /stats"),
            text("  /tasks /tools /logs /pointers /review /diff"),
#ifdef CPPLLMCODER_MCP
            text(
                "  /mcp list | add|update name=endpoint | restart|delete name"),
#endif
        };
        Element help_window =
            window(text(" Help / Shortcuts "),
                   vbox(help_lines) | size(WIDTH, GREATER_THAN, 52));
        return dbox({body, help_window | clear_under | center});
    });
}

} // namespace cockpit
