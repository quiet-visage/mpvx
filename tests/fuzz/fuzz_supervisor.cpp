// Fuzz target: when a plugin starts and stops (docs/plugin-system-spec.md §6, §28.1). Input: pairs of
// an event and the time since the last one.
#include "fuzz_support.hpp"
#include "plugin/supervisor.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>

using namespace mpvx::plugin;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace std::chrono_literals;
    Supervisor s(true);
    Supervisor::Time now{};
    std::deque<Supervisor::Time> failures;  // since the user last stepped in
    bool process = false;
    bool quitting = false;
    for (std::size_t i = 0; i + 1 < size; i += 2) {
        const auto e = static_cast<Event>(data[i] % 12);
        now += std::chrono::seconds(data[i + 1]);
        const PluginState before = s.state();
        const Step step = s.on(e, now);
        FUZZ_ASSERT(step.state == s.state() && step.state <= PluginState::Stopping);
        quitting |= e == Event::Quit;

        const bool ran = before == PluginState::Starting || before == PluginState::Ready;
        const bool failed = ran && (e == Event::Fault || e == Event::Exited);
        if (failed || (before == PluginState::Stopping && step.state != PluginState::Stopping)) process = false;
        if (e == Event::Restart || e == Event::NewVersion || e == Event::Disable) failures.clear();
        if (failed) {
            failures.push_back(now);
            while (now - failures.front() > kFailureWindow) failures.pop_front();
            FUZZ_ASSERT(failures.size() < kMaxFailures || step.state == PluginState::Failed);
        }
        if (step.spawn) {
            FUZZ_ASSERT(s.enabled() && !quitting);
            FUZZ_ASSERT(!process);  // never twice
            FUZZ_ASSERT(step.state == PluginState::Starting);
            FUZZ_ASSERT(before != PluginState::Failed || e == Event::Restart || e == Event::NewVersion);
            process = true;
        }
        FUZZ_ASSERT(step.begin_stop == (ran && step.state == PluginState::Stopping));
        FUZZ_ASSERT(step.backoff.has_value() == (failed && step.state == PluginState::Backoff));
        FUZZ_ASSERT(!step.backoff || (*step.backoff >= 1s && *step.backoff <= 8s));
        const bool should_run = step.state == PluginState::Starting || step.state == PluginState::Ready || step.state == PluginState::Stopping;
        FUZZ_ASSERT(process == should_run);
        FUZZ_ASSERT(s.enabled() || step.state == PluginState::Stopped || step.state == PluginState::Stopping);
    }
    return 0;
}
