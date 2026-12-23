#include "plugin/supervisor.hpp"

#include <algorithm>

namespace mpvx::plugin {

Supervisor::Supervisor(bool enabled, bool failed_before)
    : state_(enabled && failed_before ? PluginState::Failed : PluginState::Stopped)
    , enabled_(enabled)
{
}

Step Supervisor::start() {
    state_ = PluginState::Starting;
    return {.state = state_, .spawn = true};
}

Step Supervisor::stop(AfterStop next) {
    state_ = PluginState::Stopping;
    after_stop_ = next;
    return {.state = state_, .begin_stop = true};
}

Step Supervisor::stopped() {
    const AfterStop next = after_stop_;
    after_stop_ = AfterStop::Stay;
    state_ = PluginState::Stopped;
    if (!enabled_ || quitting_) return {.state = state_};
    if (next == AfterStop::StartAgain) return start();
    if (next == AfterStop::Block) state_ = PluginState::Blocked;
    return {.state = state_};
}

void Supervisor::forget_failures() {
    failures_.clear();
    delay_step_ = 0;
}

Step Supervisor::failed(Time now) {
    if (state_ == PluginState::Ready && now - ready_since_ >= kStableAfter) delay_step_ = 0;
    failures_.push_back(now);
    while (now - failures_.front() > kFailureWindow) failures_.pop_front();
    if (failures_.size() >= kMaxFailures) {
        state_ = PluginState::Failed;
        return {.state = state_};
    }
    state_ = PluginState::Backoff;
    const auto delay = std::chrono::seconds(1 << std::min(delay_step_++, 3));  // 1, 2, 4, 8, 8…
    return {.state = state_, .backoff = delay};
}

// The table in §6.1, by event.
Step Supervisor::on(Event e, Time now) {
    using enum PluginState;
    const bool running = state_ == Starting || state_ == Ready;
    switch (e) {
        case Event::Activate:
            if (!enabled_ || quitting_) break;
            if (state_ == Stopped) return start();
            if (state_ == Stopping && after_stop_ != AfterStop::Block) after_stop_ = AfterStop::StartAgain;
            break;
        case Event::InitReply:
            if (state_ != Starting) break;
            state_ = Ready;
            ready_since_ = now;
            break;
        case Event::Fault:
        case Event::Exited:
            if (running) return failed(now);
            if (state_ == Stopping) return stopped();
            break;
        case Event::BackoffOver:
            if (state_ == Backoff) return start();
            break;
        case Event::Disable:
            enabled_ = false;
            if (running) return stop(AfterStop::Stay);
            if (state_ == Stopping) {
                after_stop_ = AfterStop::Stay;
                break;
            }
            if (state_ == Failed) forget_failures();
            state_ = Stopped;
            break;
        case Event::Enable:
            enabled_ = true;
            break;
        case Event::Restart:
        case Event::NewVersion:
            if (!enabled_ || quitting_) break;
            if (running) return stop(AfterStop::StartAgain);
            if (state_ == Stopping && after_stop_ != AfterStop::Block) after_stop_ = AfterStop::StartAgain;
            if (state_ == Backoff || state_ == Failed) {
                forget_failures();
                return start();
            }
            if (state_ == Stopped && e == Event::Restart) return start();
            break;
        case Event::Quit:
            quitting_ = true;
            if (running) return stop(AfterStop::Stay);
            if (state_ != Stopping) state_ = Stopped;
            break;
        case Event::Block:
            if (!enabled_) break;
            if (running) return stop(AfterStop::Block);
            if (state_ == Stopping) {
                after_stop_ = AfterStop::Block;
            } else if (!quitting_) {
                state_ = Blocked;
            }
            break;
        case Event::Unblock:
            if (state_ == Blocked) state_ = Stopped;
            if (state_ == Stopping && after_stop_ == AfterStop::Block) after_stop_ = AfterStop::Stay;
            break;
    }
    return {.state = state_};
}

} // namespace mpvx::plugin
