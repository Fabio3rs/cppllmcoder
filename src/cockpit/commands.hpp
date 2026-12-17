#pragma once
#include "cockpit_consent.hpp"
#include "cockpit_state.hpp"
#include <ftxui/component/event.hpp>
#include <functional>

class IAgentDriver;
class AgentRuntime;
namespace cockpit {
struct Model;
struct Commands {
    Model &model;
    CockpitConsentProvider &consent;
    std::function<bool(const std::string &)> start_turn;

    IAgentDriver &driver;
    std::function<bool()> stop_turn;
    std::function<bool(const std::string &)> start_mcp = {};
    AgentRuntime *runtime = nullptr;

    void discardExpiredApprovals();
    void submit();
    bool handleShortcut(const ftxui::Event &event);

  private:
    void decideNext(bool allow);
    void injectPointer(std::string_view id);
    void setMode(AgentMode mode);
};
} // namespace cockpit
