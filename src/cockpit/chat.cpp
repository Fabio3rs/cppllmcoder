#include "cockpit_state.hpp"
#include "utils/utf8_text.hpp"
#include "views.hpp"
#include <algorithm>
#include <ftxui/component/event.hpp>
#include <utility>

namespace cockpit {
using namespace ftxui;

static std::string chatRoleLabel(ChatRole role) {
    switch (role) {
    case ChatRole::User:
        return "user";
    case ChatRole::Assistant:
        return "assistant";
    case ChatRole::System:
        return "system";
    case ChatRole::Tool:
        return "tool";
    }
    return "";
}

static Element renderChatItem(const ChatItem &item, bool focused) {
    auto role_label = text(chatRoleLabel(item.role) + ": ") | bold |
                      color(item.role == ChatRole::User        ? Color::Green
                            : item.role == ChatRole::Assistant ? Color::Cyan
                                                               : Color::Yellow);
    Element out;
    if (!item.collapsible) {
        out = hbox({role_label, paragraph(item.text) | flex});
    } else {
        std::string header_text =
            item.title.empty() ? (std::to_string(item.text.size()) + " bytes")
                               : item.title;
        std::string marker = item.expanded ? "[-] " : "[+] ";
        Element body =
            item.expanded
                ? paragraph(item.text) | color(Color::GrayLight)
                : paragraph(std::string(utf8::prefix_by_bytes(
                      item.text, static_cast<size_t>(item.preview_len)))) |
                      color(Color::GrayDark);
        out = vbox({hbox({text(marker) | bold | color(Color::Magenta),
                          role_label, text(header_text) | dim}),
                    body});
    }
    if (focused) {
        out = out | inverted;
    }
    return out;
}

Component chatTab(CockpitState &cockpit) {
    Component chat_tab = Renderer([&cockpit](bool focused) {
        Elements lines;
        if (!cockpit.conversation.empty()) {
            for (int i = 0; i < static_cast<int>(cockpit.conversation.size());
                 ++i) {
                lines.push_back(
                    renderChatItem(cockpit.conversation[static_cast<size_t>(i)],
                                   i == cockpit.selected_chat));
                lines.push_back(separatorEmpty());
            }
        } else {
            lines.push_back(text("No conversation yet.") |
                            color(Color::GrayDark));
        }
        if (!cockpit.chat_auto_scroll) {
            lines.push_back(separator());
            lines.push_back(
                text(" ↓ Auto-scroll paused — press End to resume ") | dim |
                color(Color::YellowLight));
        }
        auto content = vbox(std::move(lines));
        if (cockpit.chat_auto_scroll) {
            cockpit.chat_scroll_position = 1.0F;
        }
        content =
            content | focusPositionRelative(0, cockpit.chat_scroll_position);
        return window(focused ? text(" Chat/Plan ") | inverted
                              : text(" Chat/Plan "),
                      content | frame | vscroll_indicator | yframe | flex);
    });
    chat_tab = CatchEvent(chat_tab, [&cockpit](Event event) {
        if (cockpit.selected_tab != 0) {
            return false;
        }
        constexpr float kPageStep = 0.25F;
        constexpr float kWheelStep = 0.06F;
        if (event.is_mouse()) {
            auto &m = event.mouse();
            if (m.button == Mouse::WheelUp) {
                cockpit.chat_auto_scroll = false;
                cockpit.chat_scroll_position =
                    std::max(0.0F, cockpit.chat_scroll_position - kWheelStep);
                return true;
            }
            if (m.button == Mouse::WheelDown) {
                cockpit.chat_scroll_position =
                    std::min(1.0F, cockpit.chat_scroll_position + kWheelStep);
                if (cockpit.chat_scroll_position >= 1.0F) {
                    cockpit.chat_auto_scroll = true;
                }
                return true;
            }
        }
        if (event == Event::ArrowUp) {
            if (cockpit.selected_chat > 0) {
                cockpit.selected_chat--;
                cockpit.chat_auto_scroll = false;
            }
            return true;
        }
        if (event == Event::ArrowDown) {
            if (cockpit.selected_chat + 1 <
                static_cast<int>(cockpit.conversation.size())) {
                cockpit.selected_chat++;
                if (cockpit.selected_chat + 1 >=
                    static_cast<int>(cockpit.conversation.size())) {
                    cockpit.chat_auto_scroll = true;
                    cockpit.chat_scroll_position = 1.0F;
                }
            }
            return true;
        }
        if ((event == Event::Return || event == Event::Character(' ')) &&
            cockpit.selected_chat >= 0 &&
            cockpit.selected_chat <
                static_cast<int>(cockpit.conversation.size())) {
            auto &item =
                cockpit
                    .conversation[static_cast<size_t>(cockpit.selected_chat)];
            if (item.collapsible) {
                item.expanded = !item.expanded;
                return true;
            }
        }
        if (event == Event::PageUp) {
            cockpit.chat_auto_scroll = false;
            cockpit.chat_scroll_position =
                std::max(0.0F, cockpit.chat_scroll_position - kPageStep);
            return true;
        }
        if (event == Event::PageDown) {
            cockpit.chat_scroll_position =
                std::min(1.0F, cockpit.chat_scroll_position + kPageStep);
            if (cockpit.chat_scroll_position >= 1.0F) {
                cockpit.chat_auto_scroll = true;
            }
            return true;
        }
        if (event == Event::Home) {
            cockpit.chat_auto_scroll = false;
            cockpit.chat_scroll_position = 0.0F;
            return true;
        }
        if (event == Event::End) {
            cockpit.chat_auto_scroll = true;
            cockpit.chat_scroll_position = 1.0F;
            return true;
        }
        return false;
    });
    return chat_tab;
}

} // namespace cockpit
