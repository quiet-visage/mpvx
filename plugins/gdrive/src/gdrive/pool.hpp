#pragma once

// Threads for work that takes a while.

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace mpvx::gdrive {

class Pool {
public:
    using Clock = std::chrono::steady_clock;

    explicit Pool(int threads) {
        for (int i = 0; i < threads; ++i) threads_.emplace_back([this] { work(); });
    }
    ~Pool() { stop(); }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    // In this order, if there is one thread and no delay.
    void post(std::function<void()> fn, std::chrono::milliseconds delay = std::chrono::milliseconds(0)) {
        {
            std::lock_guard lock(mu_);
            if (stopped_) return;
            work_.emplace(Clock::now() + delay, std::move(fn));
        }
        cv_.notify_one();
    }
    // Waits for what is running, and drops the rest. Not on one of its own threads.
    void stop() {
        {
            std::lock_guard lock(mu_);
            stopped_ = true;
            work_.clear();
        }
        cv_.notify_all();
        threads_.clear();
    }

private:
    void work() {
        std::unique_lock lock(mu_);
        while (!stopped_) {
            if (work_.empty()) {
                cv_.wait(lock);
            } else if (const auto due = work_.begin()->first; due > Clock::now()) {
                cv_.wait_until(lock, due);
            } else {
                auto fn = std::move(work_.begin()->second);
                work_.erase(work_.begin());
                lock.unlock();
                fn();
                fn = nullptr;  // what it holds, before waiting again
                lock.lock();
            }
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::multimap<Clock::time_point, std::function<void()>> work_;
    bool stopped_{false};
    std::vector<std::jthread> threads_;
};

} // namespace mpvx::gdrive
