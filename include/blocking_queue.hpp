#pragma once

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>
#include <vector>

// Closing rejects new work but permits draining. A stop request interrupts
// the consumer immediately, leaving ownership of pending items with the queue.
template <typename T> class BlockingQueue {
  public:
    bool post(T value, bool priority = false) {
        {
            std::lock_guard lock(mutex_);
            if (closed_)
                return false;
            if (priority)
                items_.push_front(std::move(value));
            else
                items_.push_back(std::move(value));
        }
        cv_.notify_one();
        return true;
    }

    std::optional<T> wait_next(std::stop_token stop = {}) {
        std::unique_lock lock(mutex_);
        if (!wait(lock, stop))
            return {};
        return take(items_.begin());
    }

    // A single consumer can pair admission with a state transition under
    // its own lock after waking, without holding that lock while asleep.
    bool waitReady(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        return wait(lock, stop);
    }

    std::optional<T> try_pop() {
        std::lock_guard lock(mutex_);
        return take(items_.begin());
    }

    template <typename Predicate>
    std::optional<T> tryPopIf(Predicate predicate) {
        std::lock_guard lock(mutex_);
        return take(std::ranges::find_if(items_, predicate));
    }

    std::vector<T> drain() {
        std::deque<T> batch;
        {
            std::lock_guard lock(mutex_);
            batch.swap(items_);
        }
        return {std::make_move_iterator(batch.begin()),
                std::make_move_iterator(batch.end())};
    }

    std::vector<T> snapshot() const {
        std::lock_guard lock(mutex_);
        return {items_.begin(), items_.end()};
    }

    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    bool closed() const {
        std::lock_guard lock(mutex_);
        return closed_;
    }
    std::size_t size() const {
        std::lock_guard lock(mutex_);
        return items_.size();
    }
    bool empty() const { return size() == 0; }

  private:
    bool wait(std::unique_lock<std::mutex> &lock, std::stop_token stop) {
        cv_.wait(lock, stop, [&] { return closed_ || !items_.empty(); });
        return !stop.stop_requested() && !items_.empty();
    }
    std::optional<T> take(typename std::deque<T>::iterator it) {
        if (it == items_.end())
            return {};
        T result = std::move(*it);
        items_.erase(it);
        return result;
    }

    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    std::deque<T> items_;
    bool closed_ = false;
};
