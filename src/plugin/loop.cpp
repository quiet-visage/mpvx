#include "plugin/loop.hpp"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <system_error>

namespace mpvx::plugin {

Loop::Loop() : epoll_(::epoll_create1(EPOLL_CLOEXEC)), event_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = event_;
    if (epoll_ < 0 || event_ < 0 || ::epoll_ctl(epoll_, EPOLL_CTL_ADD, event_, &ev) != 0) {
        throw std::system_error(errno, std::generic_category(), "plugin loop");
    }
    thread_ = std::thread([this] { run(); });
}

Loop::~Loop() {
    stop();
    ::close(event_);
    ::close(epoll_);
}

void Loop::wake() const {
    const std::uint64_t one = 1;
    [[maybe_unused]] const auto n = ::write(event_, &one, sizeof(one));  // EAGAIN: a wake-up is pending anyway
}

void Loop::post(Task task) {
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        posted_.push_back(std::move(task));
    }
    wake();
}

void Loop::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake();
    if (thread_.joinable()) thread_.join();
}

void Loop::watch(int fd, std::uint32_t events, std::function<void(std::uint32_t)> fn) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    if (::epoll_ctl(epoll_, EPOLL_CTL_ADD, fd, &ev) == 0) {
        watched_[fd] = std::make_shared<std::function<void(std::uint32_t)>>(std::move(fn));
    }
}

void Loop::change(int fd, std::uint32_t events) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    (void)::epoll_ctl(epoll_, EPOLL_CTL_MOD, fd, &ev);
}

void Loop::unwatch(int fd) {
    if (watched_.erase(fd) > 0) (void)::epoll_ctl(epoll_, EPOLL_CTL_DEL, fd, nullptr);
}

Loop::TimerId Loop::at(Time when, Task task) {
    const TimerId id = next_timer_++;
    timers_.emplace(std::pair(when, id), std::move(task));
    timer_times_.emplace(id, when);
    return id;
}

void Loop::cancel(TimerId id) {
    if (const auto it = timer_times_.find(id); it != timer_times_.end()) {
        timers_.erase({it->second, id});
        timer_times_.erase(it);
    }
}

void Loop::run() {
    std::array<epoll_event, 32> ready;
    for (;;) {
        std::deque<Task> tasks;
        {
            std::lock_guard lock(mutex_);
            tasks.swap(posted_);
            if (tasks.empty() && stopping_) return;
        }
        for (Task& t : tasks) t();

        int timeout = -1;
        if (!tasks.empty()) {
            timeout = 0;  // they may have posted more
        } else if (!timers_.empty()) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(timers_.begin()->first.first - Clock::now()).count();
            timeout = static_cast<int>(std::clamp<std::int64_t>(left, 0, 60'000));
        }
        const int n = ::epoll_wait(epoll_, ready.data(), static_cast<int>(ready.size()), timeout);
        for (int i = 0; i < n; ++i) {
            const epoll_event& e = ready[static_cast<std::size_t>(i)];
            if (e.data.fd == event_) {
                std::uint64_t count = 0;
                [[maybe_unused]] const auto r = ::read(event_, &count, sizeof(count));
                continue;
            }
            // An earlier callback of this round may have stopped watching it.
            if (const auto it = watched_.find(e.data.fd); it != watched_.end()) {
                const auto fn = it->second;  // it may do so itself
                (*fn)(e.events);
            }
        }
        const Time now = Clock::now();
        while (!timers_.empty() && timers_.begin()->first.first <= now) {
            const auto node = timers_.extract(timers_.begin());
            timer_times_.erase(node.key().second);
            node.mapped()();
        }
    }
}

void Worker::post(std::function<void()> task) {
    std::lock_guard lock(mutex_);
    if (stopping_) return;
    tasks_.push_back(std::move(task));
    if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
    cv_.notify_one();
}

void Worker::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
}

void Worker::run() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
            if (tasks_.empty()) return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        task();
    }
}

} // namespace mpvx::plugin
