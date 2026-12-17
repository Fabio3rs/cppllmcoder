#pragma once
#include "event_driver.hpp"

class CockpitAgentDriver final : public EventDriver {
  public:
    using EventDriver::beginTurn;
    using EventDriver::EventDriver;
    std::optional<std::string> next_injection() override;
    void inject(std::string message) override;

  private:
    BlockingQueue<std::string> inject_queue_;
};
