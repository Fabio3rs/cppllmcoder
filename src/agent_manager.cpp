#include "agent_runtime.hpp"

AgentManager::~AgentManager() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
    }
    // Keep the registry alive until all callbacks have returned.
    for (auto &[_, record] : registry_) {
        if (record->runtime)
            record->runtime->requestShutdown();
        else
            record->driver->request_stop();
    }
    for (auto &[_, record] : registry_) {
        if (record->runtime)
            record->runtime->join();
        else if (record->worker.joinable())
            record->worker.join();
    }
}

AgentManager::Record *AgentManager::find(std::string_view id) const {
    auto it = registry_.find(std::string(id));
    return it == registry_.end() ? nullptr : it->second.get();
}

AgentManager::Record &AgentManager::insert(std::string id,
                                           std::shared_ptr<IAgentDriver> driver,
                                           std::optional<std::string> parent) {
    if (closing_ || find(id))
        throw std::logic_error("Agent manager closing or duplicate agent ID");
    auto rec = std::make_unique<Record>();
    rec->status.agent_id = id;
    rec->status.parent_id = std::move(parent);
    rec->status.started_at = std::chrono::system_clock::now();
    rec->driver = std::move(driver);
    return *registry_.emplace(std::move(id), std::move(rec)).first->second;
}

AgentHandle AgentManager::attach(std::shared_ptr<AgentRuntime> runtime,
                                 std::optional<std::string> parent) {
    if (!runtime)
        throw std::invalid_argument("Missing runtime");
    std::lock_guard lock(mutex_);
    auto &rec = insert(runtime->id(), runtime, std::move(parent));
    rec.runtime = runtime;
    return {runtime->id(), runtime, runtime->completion()};
}

AgentHandle AgentManager::spawn(std::string id,
                                std::shared_ptr<IAgentDriver> driver,
                                std::function<std::string(IAgentDriver &)> task,
                                std::optional<std::string> parent) {
    std::promise<std::string> promise;
    auto future = promise.get_future().share();
    std::lock_guard guard(mutex_);
    auto &rec = insert(id, driver, std::move(parent));
    try {
        rec.worker = std::jthread([this, &rec, execute = std::move(task),
                                   output = std::move(promise)]() mutable {
            std::string result;
            std::exception_ptr failure;
            std::string error;
            try {
                result = execute(*rec.driver);
            } catch (const std::exception &ex) {
                failure = std::current_exception();
                error = ex.what();
            } catch (...) {
                failure = std::current_exception();
                error = "Unknown agent error";
            }
            {
                std::lock_guard lock(mutex_);
                rec.status = snapshot(rec);
                rec.status.state =
                    failure ? AgentState::Errored : AgentState::Finished;
                rec.status.finished_at = std::chrono::system_clock::now();
                rec.status.last_error = error;
            }
            if (failure) {
                bus_->post(EvAgentError{rec.status.agent_id, error});
                output.set_exception(failure);
            } else {
                bus_->post(EvAgentFinished{rec.status.agent_id, result});
                output.set_value(std::move(result));
            }
        });
    } catch (...) {
        registry_.erase(id);
        throw;
    }
    return {std::move(id), std::move(driver), std::move(future)};
}

AgentHandle
AgentManager::spawn_auto(std::string id, AutoDriver::Config cfg,
                         std::function<std::string(IAgentDriver &)> task,
                         std::optional<std::string> parent) {
    return spawn(id, std::make_shared<AutoDriver>(bus_, id, cfg),
                 std::move(task), std::move(parent));
}

AgentHandle
AgentManager::spawn_subagent(std::string id, SubAgentDriver::Config cfg,
                             std::function<std::string(IAgentDriver &)> task,
                             std::optional<std::string> parent) {
    if (!parent && !cfg.parent_id.empty())
        parent = cfg.parent_id;
    return spawn(id, std::make_shared<SubAgentDriver>(bus_, id, std::move(cfg)),
                 std::move(task), std::move(parent));
}

std::shared_ptr<InteractiveDriver>
AgentManager::spawn_interactive(std::string id,
                                std::function<void(IAgentDriver &)> task,
                                std::optional<std::string> parent) {
    auto driver = std::make_shared<InteractiveDriver>(bus_, id);
    spawn(
        id, driver,
        [fn = std::move(task)](IAgentDriver &d) {
            fn(d);
            return std::string{};
        },
        std::move(parent));
    return driver;
}

AgentStatus AgentManager::snapshot(const Record &record) {
    auto result = record.status;
    if (!result.finished_at)
        result.runtime_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - record.started);
    if (record.runtime) {
        const auto state = record.runtime->snapshot();
        result.state = state.state == RuntimeState::Stopped
                           ? AgentState::Finished
                       : state.parked ? AgentState::Waiting
                                      : AgentState::Running;
        result.last_error = state.last_error;
        result.finished_at = state.finished_at;
        if (state.finished_steady)
            result.runtime_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    *state.finished_steady - record.started);
    }
    return result;
}

bool AgentManager::park_agent(std::string_view id, std::string reason) {
    std::lock_guard lock(mutex_);
    auto *rec = find(id);
    if (!rec || rec->status.finished_at ||
        (rec->runtime && !rec->runtime->park()))
        return false;
    rec->status.state = AgentState::Waiting;
    rec->reason = std::move(reason);
    return true;
}

bool AgentManager::wake_agent(std::string_view id) {
    std::lock_guard lock(mutex_);
    auto *rec = find(id);
    if (!rec || rec->status.finished_at ||
        (rec->runtime && !rec->runtime->wake()))
        return false;
    rec->status.state = AgentState::Running;
    rec->reason.clear();
    return true;
}

std::optional<std::string>
AgentManager::waiting_reason(std::string_view id) const {
    std::lock_guard lock(mutex_);
    auto *rec = find(id);
    if (!rec || snapshot(*rec).state != AgentState::Waiting)
        return {};
    return rec->reason;
}

std::optional<AgentStatus> AgentManager::status(std::string_view id) const {
    std::lock_guard lock(mutex_);
    auto *rec = find(id);
    if (!rec)
        return {};
    return snapshot(*rec);
}

std::vector<AgentStatus> AgentManager::list() const {
    std::lock_guard lock(mutex_);
    std::vector<AgentStatus> result;
    for (const auto &[_, rec] : registry_)
        result.push_back(snapshot(*rec));
    return result;
}

std::vector<std::string>
AgentManager::children_of(std::string_view parent) const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> result;
    for (const auto &[id, rec] : registry_)
        if (rec->status.parent_id == parent)
            result.push_back(id);
    return result;
}

bool AgentManager::inject_into(std::string_view id, std::string message) const {
    std::lock_guard lock(mutex_);
    auto *rec = find(id);
    if (closing_ || !rec || rec->status.finished_at)
        return false;
    if (rec->runtime)
        return rec->runtime->sendMessage(std::move(message));
    rec->driver->inject(std::move(message));
    rec->status.state = AgentState::Running;
    rec->reason.clear();
    return true;
}

bool AgentManager::request_stop(std::string_view id) const {
    std::unique_lock lock(mutex_);
    auto *rec = find(id);
    if (!rec || rec->status.finished_at)
        return false;
    lock.unlock();
    if (rec->runtime)
        return rec->runtime->stopTurn();
    rec->driver->request_stop();
    return true;
}
