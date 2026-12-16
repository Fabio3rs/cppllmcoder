#include "model.hpp"
#include "views.hpp"
#include <ftxui/component/event.hpp>

namespace cockpit {
using namespace ftxui;

Component composer(Model &model, std::function<void()> submit_input) {
    auto &cockpit = model.state;
    auto &composer_multiline = model.multiline;
    InputOption input_option = InputOption::Default();
    input_option.content = &cockpit.input_value;
    input_option.placeholder = "";
    input_option.multiline = true;
    input_option.on_enter = submit_input;
    Component input_component = Input(input_option);
    input_component = CatchEvent(
        input_component, [&cockpit, &composer_multiline, submit_input,
                          in_bracketed_paste = false,
                          paste_buffer = std::string{}](Event event) mutable {
            if (event == Event::Special("\033[200~")) {
                in_bracketed_paste = true;
                paste_buffer.clear();
                return true;
            }
            if (event == Event::Special("\033[201~")) {
                in_bracketed_paste = false;
                cockpit.input_value += paste_buffer;
                paste_buffer.clear();
                return true;
            }
            if (in_bracketed_paste) {
                if (event == Event::Return || event == Event::CtrlM ||
                    event == Event::CtrlJ) {
                    paste_buffer.push_back('\n');
                    return true;
                }
                if (event.is_character()) {
                    paste_buffer += event.character();
                    return true;
                }
                return true;
            }
            // FTXUI maps Return and Ctrl+J to the same byte.
            if (event == Event::Return || event == Event::CtrlM) {
                if (composer_multiline) {
                    cockpit.input_value.push_back('\n');
                } else {
                    submit_input();
                }
                return true;
            }
            return false;
        });
    Component multiline_toggle = Checkbox("Multiline", &composer_multiline);
    Component send_button = Button("Send", submit_input);
    Component composer_row =
        Container::Horizontal({multiline_toggle, input_component, send_button});

    input_component->TakeFocus();
    return Renderer(composer_row,
                    [multiline_toggle, input_component, send_button] {
                        return hbox(Elements{
                                   text(" ❯ ") | bold | color(Color::Magenta),
                                   multiline_toggle->Render(),
                                   separatorEmpty(),
                                   input_component->Render() | flex,
                                   separatorEmpty(),
                                   send_button->Render(),
                               }) |
                               border;
                    });
}

} // namespace cockpit
