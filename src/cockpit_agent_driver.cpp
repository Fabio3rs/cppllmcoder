#include "cockpit_agent_driver.hpp"

EventDriver::EventDriver(std::shared_ptr<AgentEventBus> bus,
                         std::string agent_id)
    : bus_(std::move(bus)), agent_id_(std::move(agent_id)) {}

void EventDriver::on_token(std::string_view token) {
    bus_->post(EvToken{agent_id_, std::string(token)});
}

void EventDriver::on_turn_complete(std::string_view response) {
    if (stop_requested())
        return;
    bus_->post(EvTurnComplete{agent_id_, std::string(response)});
}

void EventDriver::on_tool_result(std::string_view tool_name, bool success,
                                 std::string_view summary) {
    bus_->post(EvToolCall{
        agent_id_, std::string(tool_name), {}, success, std::string(summary)});
}

void EventDriver::on_retry(int attempt) {
    bus_->post(EvRetry{agent_id_, attempt});
}

bool EventDriver::stop_requested() const {
    return stop_.load(std::memory_order_relaxed);
}

void EventDriver::request_stop() {
    stop_.store(true, std::memory_order_relaxed);
}

std::optional<std::string> CockpitAgentDriver::next_injection() {
    return inject_queue_.try_pop();
}

void CockpitAgentDriver::inject(std::string message) {
    inject_queue_.post(std::move(message));
}

std::optional<std::chrono::milliseconds> EventDriver::timeout() const {
    return std::nullopt; // Interativo: sem timeout
}

bool EventDriver::should_finish(int idle_turns) const { return idle_turns > 0; }
