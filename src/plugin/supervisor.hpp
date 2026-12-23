#pragma once

// When a plugin runs (docs/plugin-system-spec.md §6). Pure: it is told what happened and says what
// to do; the host does it.

#include "mpvx/plugin.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>

namespace mpvx::plugin {

inline constexpr int kMaxFailures = 5;
inline constexpr std::chrono::minutes kFailureWindow{5};
inline constexpr std::chrono::seconds kStableAfter{60};  // in Ready: the next delay is 1 s again

enum class Event : uint8_t {
    Activate,     // something needs the plugin, and the host's checks passed
    InitReply,    // it answered `initialize`
    Fault,        // it hangs, broke the protocol, or didn't answer in time: the host kills it
    BackoffOver,  // the delay from Step::backoff has passed
    Exited,       // the process is gone
    Disable,
    Enable,
    Restart,
    NewVersion,   // updated, or a folder it may use changed (§7.3)
    Quit,
    Block,        // a check failed: no sandbox, not approved, revoked…
    Unblock,      // the checks pass again
};

// What the host does after an event.
struct Step {
    PluginState state{PluginState::Stopped};
    bool spawn{false};       // start the process
    bool begin_stop{false};  // start the steps of §6.4
    std::optional<std::chrono::milliseconds> backoff{};  // report BackoffOver after this long
    friend bool operator==(const Step&, const Step&) = default;
};

class Supervisor {
public:
    using Time = std::chrono::steady_clock::time_point;

    // `failed_before`: this version was given up on in an earlier session.
    explicit Supervisor(bool enabled, bool failed_before = false);
    Step on(Event e, Time now);
    [[nodiscard]] PluginState state() const noexcept { return state_; }
    [[nodiscard]] bool enabled() const noexcept { return enabled_; }

private:
    enum class AfterStop : uint8_t { Stay, StartAgain, Block };

    Step start();
    Step stop(AfterStop next);
    Step stopped();
    Step failed(Time now);
    void forget_failures();

    PluginState state_{PluginState::Stopped};
    AfterStop after_stop_{AfterStop::Stay};
    bool enabled_{false};
    bool quitting_{false};
    std::deque<Time> failures_;
    int delay_step_{0};
    Time ready_since_{};
};

} // namespace mpvx::plugin
