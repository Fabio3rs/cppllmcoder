#pragma once

#include "agent_types.hpp"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

// TUI-aware consent provider: instead of blocking on stdin, it posts
// a pending approval to the cockpit state and waits for the UI thread
// to resolve it via approve/deny.
class CockpitConsentProvider : public IToolConsentProvider {
  public:
    // The callback is invoked (from the agent thread) when approval is needed.
    // It should post the request to the cockpit approval queue and return.
    using RequestCallback = std::function<void(const ToolInvocationContext &ctx,
                                               const std::string &approval_id)>;

    explicit CockpitConsentProvider(
        bool auto_approve = false,
        std::chrono::milliseconds timeout = std::chrono::seconds(120))
        : auto_approve_(auto_approve), timeout_(timeout) {}

    void set_auto_approve(bool v) {
        std::lock_guard lock(mutex_);
        auto_approve_ = v;
    }

    void beginTurn() override {
        std::lock_guard lock(mutex_);
        cancelled_ = false;
    }

    void cancelTurn() override {
        std::lock_guard lock(mutex_);
        cancelled_ = true;
        cv_.notify_all();
    }

    void set_request_callback(RequestCallback cb) {
        std::lock_guard lock(mutex_);
        on_request_ = std::move(cb);
    }

    // Called by the agent thread (via ToolRegistry wiring).
    // Blocks until the TUI thread calls resolve().
    ToolDecision requestToolUse(const ToolInvocationContext &ctx) override {
        std::unique_lock lock(mutex_);
        if (cancelled_ || !pending_id_.empty()) {
            return {ToolDecisionKind::Deny,
                    "turn cancelled or approval pending",
                    {}};
        }
        if (auto_approve_)
            return {ToolDecisionKind::Allow, "auto-approved", {}};
        if (!on_request_)
            return {ToolDecisionKind::Deny, "no operator available", {}};

        pending_id_ =
            "consent-" + std::to_string(++counter_) + "-" + ctx.metadata.name;
        on_request_(ctx, pending_id_);
        cv_.wait_for(lock, timeout_, [&] {
            return cancelled_ || pending_decision_.has_value();
        });
        pending_id_.clear();
        auto decision = std::exchange(pending_decision_, std::nullopt);
        if (cancelled_)
            return {ToolDecisionKind::Deny, "turn cancelled", {}};
        return decision.value_or(
            ToolDecision{ToolDecisionKind::Deny, "approval timeout", {}});
    }

    bool resolve(const std::string &approval_id, ToolDecision decision) {
        std::lock_guard lock(mutex_);
        if (cancelled_ || pending_decision_ || pending_id_.empty() ||
            pending_id_ != approval_id)
            return false;
        pending_decision_ = std::move(decision);
        cv_.notify_all();
        return true;
    }

    std::optional<std::string> pending_approval_id() const {
        std::lock_guard lock(mutex_);
        if (cancelled_ || pending_decision_ || pending_id_.empty())
            return std::nullopt;
        return pending_id_;
    }

  private:
    bool auto_approve_;
    const std::chrono::milliseconds timeout_;
    bool cancelled_ = false;
    int counter_ = 0;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::string pending_id_;
    std::optional<ToolDecision> pending_decision_;
    RequestCallback on_request_;
};
