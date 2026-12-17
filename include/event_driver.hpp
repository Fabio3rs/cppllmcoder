#pragma once

#include "agent_driver.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

// Forwards one agent’s execution events without depending on a frontend.
class EventDriver : public IAgentDriver {
  public:
    explicit EventDriver(std::shared_ptr<AgentEventBus> bus,
                         std::string agent_id = "main");

    void on_token(std::string_view token) override;
    void on_turn_complete(std::string_view response) override;
    void on_tool_result(std::string_view tool_name, bool success,
                        std::string_view summary) override;
    void on_retry(int attempt) override;

    bool stop_requested() const override;
    void request_stop() override;

    std::optional<std::chrono::milliseconds> timeout() const override;
    bool should_finish(int idle_turns) const override;

  protected:
    void beginTurn() { stop_.store(false); }

  private:
    std::shared_ptr<AgentEventBus> bus_;
    std::string agent_id_;
    std::atomic<bool> stop_{false};
};
