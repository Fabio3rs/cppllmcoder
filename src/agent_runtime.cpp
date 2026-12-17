#include "agent_runtime.hpp"

std::string_view activityName(AgentActivity activity) {
    switch (activity) {
    case AgentActivity::Idle:
        return "Idle";
    case AgentActivity::Generating:
        return "Generating";
    case AgentActivity::ExecutingLua:
        return "Executing Lua";
    case AgentActivity::ExecutingTool:
        return "Executing tool";
    case AgentActivity::WaitingForApproval:
        return "Waiting for approval";
    case AgentActivity::UpdatingMcp:
        return "Updating MCP";
    case AgentActivity::Cancelling:
        return "Cancelling";
    }
    return "Unknown";
}

AgentRuntime::AgentRuntime(std::shared_ptr<AgentEventBus> bus, std::string id,
                           Run run)
    : EventDriver(bus, id), events_(std::move(bus)), id_(std::move(id)),
      run_(std::move(run)) {
    status_.state = RuntimeState::Running;
    worker_ = std::jthread([this] { loop(lifetime_.get_token()); });
}

AgentRuntime::~AgentRuntime() {
    requestShutdown();
    join();
}

bool AgentRuntime::sendMessage(std::string content, DeliveryMode mode) {
    std::unique_lock lock(mutex_);
    if (status_.state != RuntimeState::Running || content.empty())
        return false;
    auto cancel = mode == DeliveryMode::Interrupt
                      ? cancelLocked()
                      : std::stop_source(std::nostopstate);
    mailbox_.post(AgentMessage{++serial_, std::move(content), mode},
                  mode == DeliveryMode::Interrupt && !admin_pending_);
    status_.parked = false;
    events_->post(EvRuntimeChanged{});
    lock.unlock();
    cancel.request_stop();
    return true;
}

void AgentRuntime::inject(std::string content) {
    sendMessage(std::move(content));
}

bool AgentRuntime::administer(std::function<void()> work) {
    std::lock_guard lock(mutex_);
    if (!work || status_.state != RuntimeState::Running || active_ ||
        status_.activity != AgentActivity::Idle || !mailbox_.empty() ||
        status_.parked)
        return false;
    admin_pending_ = true;
    status_.activity = AgentActivity::UpdatingMcp;
    mailbox_.post(std::move(work));
    events_->post(EvRuntimeChanged{});
    return true;
}

std::stop_token AgentRuntime::turnToken() const {
    std::lock_guard lock(mutex_);
    return turn_stop_.get_token();
}

// Notify arbitrary callbacks after releasing the state lock. A copied stop
// source can only cancel its own turn even if the next one has already begun.
std::stop_source AgentRuntime::cancelLocked() {
    if (!active_ || stop_requested())
        return std::stop_source(std::nostopstate);
    EventDriver::request_stop();
    status_.activity = AgentActivity::Cancelling;
    events_->post(EvRuntimeChanged{});
    return turn_stop_;
}

void AgentRuntime::request_stop() { stopTurn(); }

bool AgentRuntime::stopTurn() {
    std::unique_lock lock(mutex_);
    auto cancel = cancelLocked();
    lock.unlock();
    return cancel.request_stop();
}

void AgentRuntime::requestShutdown() {
    std::unique_lock lock(mutex_);
    if (status_.state != RuntimeState::Running)
        return;
    status_.state = RuntimeState::Stopping;
    mailbox_.close();
    lifetime_.request_stop();
    auto cancel = cancelLocked();
    events_->post(EvRuntimeChanged{});
    lock.unlock();
    cancel.request_stop();
}

void AgentRuntime::join() {
    std::call_once(joined_, [this] { worker_.join(); });
}

bool AgentRuntime::park() {
    std::lock_guard lock(mutex_);
    if (status_.state != RuntimeState::Running || active_ ||
        !mailbox_.empty() || status_.activity != AgentActivity::Idle)
        return false;
    status_.parked = true;
    events_->post(EvRuntimeChanged{});
    return true;
}

bool AgentRuntime::wake() {
    std::lock_guard lock(mutex_);
    if (status_.state != RuntimeState::Running)
        return false;
    status_.parked = false;
    events_->post(EvRuntimeChanged{});
    return true;
}

AgentSnapshot AgentRuntime::snapshot() const {
    std::lock_guard lock(mutex_);
    auto result = status_;
    // While blocked in native code the Lua instruction hook cannot fire.
    // Project only the elapsed wait from the sample taken at tool entry.
    if (result.lua.running &&
        (result.activity == AgentActivity::ExecutingTool ||
         result.activity == AgentActivity::WaitingForApproval)) {
        const auto wait = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - lua_sample_time_);
        result.lua.elapsed_us += wait.count();
        result.lua.tool_us += wait.count();
    }
    result.pending = mailbox_.size() - (admin_pending_ ? 1U : 0U);
    return result;
}

std::vector<AgentMessage> AgentRuntime::pending() const {
    std::vector<AgentMessage> items;
    for (auto &entry : mailbox_.snapshot())
        if (auto *message = std::get_if<AgentMessage>(&entry))
            items.push_back(std::move(*message));
    return items;
}

std::string AgentRuntime::consume(AgentMessage message) {
    events_->post(
        EvMessageConsumed{id_, status_.turn_id, message.id, message.content});
    return std::move(message.content);
}

std::optional<std::string> AgentRuntime::next_injection() {
    std::lock_guard lock(mutex_);
    if (!active_ || stop_requested())
        return {};
    auto message = mailbox_.tryPopIf([](const auto &entry) {
        auto *item = std::get_if<AgentMessage>(&entry);
        return item && item->delivery == DeliveryMode::Inject;
    });
    if (!message)
        return {};
    return consume(std::get<AgentMessage>(std::move(*message)));
}

void AgentRuntime::on_activity(AgentActivity activity, std::string_view tool) {
    std::lock_guard lock(mutex_);
    if (stop_requested())
        return;
    status_.activity = activity;
    status_.current_tool = tool;
    events_->post(EvRuntimeChanged{});
}

void AgentRuntime::on_lua_stats(const LuaStats &stats) {
    std::lock_guard lock(mutex_);
    lua_sample_time_ = std::chrono::steady_clock::now();
    status_.lua = stats;
    events_->post(EvRuntimeChanged{});
}

void AgentRuntime::on_inference_start() {
    std::lock_guard lock(mutex_);
    if (!stop_requested())
        status_.activity = AgentActivity::Generating;
    events_->post(
        EvInferenceStarted{id_, status_.turn_id, ++status_.inference_id});
}

void AgentRuntime::on_inference_failed(std::string_view error) {
    std::lock_guard lock(mutex_);
    status_.last_error = error;
}

void AgentRuntime::loop(std::stop_token stop) {
    while (mailbox_.waitReady(stop)) {
        std::unique_lock lock(mutex_);
        if (stop.stop_requested())
            break;
        auto message = mailbox_.try_pop();
        status_.last_error.clear();
        try {
            if (auto *operation = std::get_if<AdminOperation>(&*message)) {
                admin_pending_ = false;
                lock.unlock();
                (*operation)();
            } else {
                beginTurn();
                active_ = true;
                ++status_.turn_id;
                status_.inference_id = 0;
                status_.activity = AgentActivity::Generating;
                turn_stop_ = std::stop_source{};
                auto input =
                    consume(std::get<AgentMessage>(std::move(*message)));
                lock.unlock();
                run_(input, *this);
            }
        } catch (...) {
            if (!lock.owns_lock())
                lock.lock();
            try {
                throw;
            } catch (const std::exception &e) {
                status_.last_error = e.what();
            } catch (...) {
                status_.last_error = "Unknown worker error";
            }
        }
        if (!lock.owns_lock())
            lock.lock();
        if (active_)
            events_->post(EvRuntimeTurnEnded{
                id_, status_.turn_id, stop_requested(), status_.last_error});
        else if (!status_.last_error.empty())
            events_->post(EvAgentError{id_, status_.last_error});
        active_ = false;
        status_.activity = AgentActivity::Idle;
        status_.current_tool.clear();
        events_->post(EvRuntimeChanged{});
    }
    std::lock_guard lock(mutex_);
    status_.state = RuntimeState::Stopped;
    status_.finished_at = std::chrono::system_clock::now();
    status_.finished_steady = std::chrono::steady_clock::now();
    finished_.set_value({});
    events_->post(EvRuntimeChanged{});
}
