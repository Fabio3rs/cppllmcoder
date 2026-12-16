#pragma once
#include <ftxui/component/component.hpp>
#include <functional>
struct CockpitState;
namespace cockpit {
struct Model;
ftxui::Component chatTab(CockpitState &state);
ftxui::Component contentTabs(Model &model);
ftxui::Component composer(Model &model, std::function<void()> submit);
ftxui::Component layout(Model &model, ftxui::Component composer,
                        std::function<bool()> is_busy);
} // namespace cockpit
