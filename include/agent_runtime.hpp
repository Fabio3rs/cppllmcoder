#pragma once

#include "event_driver.hpp"

enum class DeliveryMode { Inject, Enqueue, Interrupt };
enum class RuntimeState { Starting, Running, Stopping, Stopped };

struct AgentMessage {
    std::uint64_t id;
    std::string content;
    DeliveryMode delivery;
};

using AdminOperation = std::function<void()>;
using AgentMailbox = BlockingQueue<std::variant<AgentMessage, AdminOperation>>;

struct AgentSnapshot {
    RuntimeState state = RuntimeState::Starting;
    AgentActivity activity = AgentActivity::Idle;
    std::uint64_t turn_id = 0;
    std::uint64_t inference_id = 0;
    std::size_t pending = 0;
    std::string current_tool;
    std::string last_error;
    LuaStats lua;
    bool parked = false;
    std::optional<std::chrono::system_clock::time_point> finished_at;
    std::optional<std::chrono::steady_clock::time_point> finished_steady;
};

std::string_view activityName(AgentActivity activity);

// The worker is the sole consumer of both chat and administrative work.
// Dependencies captured by the callbacks must survive join().
class AgentRuntime final : public EventDriver {
  public:
    using Run = std::function<void(std::string_view, IAgentDriver &)>;
    AgentRuntime(std::shared_ptr<AgentEventBus> bus, std::string id, Run run);
    std::stop_token turnToken() const override;
    ~AgentRuntime() override;

    bool sendMessage(std::string content,
                     DeliveryMode mode = DeliveryMode::Inject);
    bool administer(std::function<void()> work);
    bool stopTurn();
    void requestShutdown();
    void join();
    AgentSnapshot snapshot() const;
    std::vector<AgentMessage> pending() const;
    bool park();
    bool wake();
    std::shared_future<std::string> completion() const { return completion_; }
    const std::string &id() const { return id_; }

    void inject(std::string content) override;
    void request_stop() override;

  private:
    void loop(std::stop_token stop);
    std::stop_source cancelLocked();
    std::string consume(AgentMessage message);
    std::optional<std::string> next_injection() override;
    void on_activity(AgentActivity activity, std::string_view tool) override;
    void on_lua_stats(const LuaStats &stats) override;
    void on_inference_start() override;
    void on_inference_failed(std::string_view error) override;

    std::shared_ptr<AgentEventBus> events_;
    std::string id_;
    Run run_;
    std::stop_source turn_stop_{std::nostopstate};
    mutable std::mutex mutex_;
    AgentMailbox mailbox_;
    AgentSnapshot status_;
    std::chrono::steady_clock::time_point lua_sample_time_;
    std::uint64_t serial_ = 0;
    bool admin_pending_ = false;
    bool active_ = false;
    std::promise<std::string> finished_;
    std::shared_future<std::string> completion_ =
        finished_.get_future().share();
    std::stop_source lifetime_;
    std::once_flag joined_;
    std::jthread worker_;
};
