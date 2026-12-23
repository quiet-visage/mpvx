#pragma once

// The two threads of PluginHost (docs/plugin-system-spec.md §3.3): T9 waits for descriptors, timers
// and posted work; T10 runs work that may block.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace mpvx::plugin {

class Loop {
public:
    using Clock = std::chrono::steady_clock;  // CLOCK_MONOTONIC: stands still while suspended
    using Time = Clock::time_point;
    using Task = std::function<void()>;
    using TimerId = std::uint64_t;

    Loop();
    ~Loop();  // stop()
    Loop(const Loop&) = delete;
    Loop& operator=(const Loop&) = delete;

    // Any thread. Tasks run in the order posted; after stop() they are dropped.
    void post(Task task);
    // Runs what was posted before, then ends the thread. Not from the loop itself.
    void stop();
    [[nodiscard]] bool on_loop() const noexcept { return std::this_thread::get_id() == thread_.get_id(); }

    // The rest only on the loop. `events` and the argument are epoll's.
    void watch(int fd, std::uint32_t events, std::function<void(std::uint32_t)> fn);
    void change(int fd, std::uint32_t events);
    void unwatch(int fd);  // before closing it; also from inside its own callback
    TimerId at(Time when, Task task);
    void cancel(TimerId id);  // 0 and timers that ran already are ignored
    [[nodiscard]] TimerId next_timer() const noexcept { return next_timer_; }  // what at() will return

private:
    void run();
    void wake() const;

    int epoll_{-1};
    int event_{-1};
    std::mutex mutex_;
    std::deque<Task> posted_;
    bool stopping_{false};

    // Loop thread only.
    std::map<int, std::shared_ptr<std::function<void(std::uint32_t)>>> watched_;
    std::map<std::pair<Time, TimerId>, Task> timers_;
    std::map<TimerId, Time> timer_times_;
    TimerId next_timer_{1};
    std::thread thread_;
};

// Runs tasks one after another on its own thread, which starts with the first one.
class Worker {
public:
    ~Worker() { stop(); }
    void post(std::function<void()> task);
    void stop();  // runs what was posted before, then ends the thread

private:
    void run();
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> tasks_;
    bool stopping_{false};
    std::thread thread_;
};

} // namespace mpvx::plugin
