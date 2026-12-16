#include "model.hpp"
#include "views.hpp"
#include <algorithm>
#include <ranges>
#include <utility>

namespace cockpit {
using namespace ftxui;

static Component menuTab(std::string title, std::string empty_message,
                         std::vector<std::string> &entries, int &selected) {
    auto menu = Menu(&entries, &selected);
    return Renderer(menu, [menu, &entries, title = std::move(title),
                           empty_message = std::move(empty_message)] {
        auto body =
            entries.empty()
                ? text(empty_message) | color(Color::GrayDark)
                : menu->Render() | frame | vscroll_indicator | yframe | flex;
        return window(text(title), body);
    });
}

Component contentTabs(Model &model) {
    auto &cockpit = model.state;
    auto &diff_entries = model.diff_entries;
    Component diff_menu = Menu(&diff_entries, &cockpit.selected_diff);
    Component diff_detail = Renderer([&cockpit] {
        if (cockpit.diff_hunks.empty()) {
            return text("No diff selected.") | color(Color::GrayDark);
        }
        const auto &h =
            cockpit.diff_hunks[static_cast<size_t>(cockpit.selected_diff)];
        Elements lines;
        for (const auto &line : h.lines | std::views::take(80)) {
            Color c = Color::White;
            if (!line.empty()) {
                if (line[0] == '+')
                    c = Color::Green;
                else if (line[0] == '-')
                    c = Color::Red;
            }
            lines.push_back(text(line) | color(c));
        }
        return vbox(std::move(lines)) | frame | flex;
    });
    Component diff_tab = Renderer(
        Container::Vertical({diff_menu, diff_detail}),
        [diff_menu, diff_detail, &diff_entries] {
            if (diff_entries.empty()) {
                return window(text(" Diff "),
                              text("No diff yet.") | color(Color::GrayDark));
            }
            return window(text(" Diff "),
                          vbox({diff_menu->Render() | frame |
                                    vscroll_indicator | yframe | flex,
                                diff_detail->Render() | flex}));
        });
    Component review_tab = Renderer([&cockpit] {
        Elements lines;
        lines.push_back(text("Review") | bold);
        if (cockpit.approvals.empty()) {
            lines.push_back(text("No pending approvals.") |
                            color(Color::GrayDark));
        } else {
            for (const auto &a : cockpit.approvals) {
                lines.push_back(text(a.action_id + " " + a.title));
            }
        }
        return window(text(" Review "), vbox(std::move(lines)) | flex);
    });

#ifdef CPPLLMCODER_MCP
    auto servers =
        menuTab(" MCP servers ", "No servers. Use /mcp add name=endpoint",
                model.mcp_entries, model.selected_mcp);
    auto action = [&model](std::string label, std::string verb) {
        return Button(label, [&model, verb] {
            auto &state = model.state;
            if (!state.input_value.empty()) {
                state.current_action =
                    "Clear the composer before preparing a command";
                return;
            }
            std::string alias;
            if (verb != "add") {
                if (model.mcp_names.empty()) {
                    state.current_action = "Select a server first";
                    return;
                }
                alias =
                    model.mcp_names.at(static_cast<size_t>(model.selected_mcp));
            }
            state.input_value =
                "/mcp " + verb + " " + alias + (verb == "update" ? "=" : "");
            state.current_action =
                "Tab to the composer, check the command and press Enter";
        });
    };
    auto controls = Container::Horizontal(
        {action("Add", "add"), action("Update", "update"),
         action("Restart", "restart"), action("Delete", "delete")});
    auto mcp = Renderer(Container::Vertical({servers, controls}), [servers,
                                                                   controls] {
        return vbox(
            {servers->Render() | flex, controls->Render(),
             text(" /mcp add|update name=/absolute/path or "
                  "name=http://host/mcp"),
             text(" /mcp restart|delete name    Enter in composer confirms")});
    });
#endif
    return Container::Tab(
        {
            chatTab(cockpit),
            menuTab(" Tasks ", "No tasks yet.", model.task_entries,
                    cockpit.selected_task),
            menuTab(" Pointers ", "No pointers yet.", model.pointer_entries,
                    cockpit.selected_pointer),
            diff_tab,
            menuTab(" Tools ", "No tools yet.", model.tool_entries,
                    cockpit.selected_tool),
            menuTab(" Logs ", "No logs yet.", model.log_entries,
                    cockpit.selected_log),
            review_tab,
#ifdef CPPLLMCODER_MCP
            mcp,
#endif
        },
        &cockpit.selected_tab);
}

} // namespace cockpit
