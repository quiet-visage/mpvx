// When a plugin runs (docs/plugin-system-spec.md §6.1, §6.3, §19.1).
#include "plugin/supervisor.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators_all.hpp>

#include <chrono>
#include <optional>
#include <random>
#include <vector>

using namespace mpvx::plugin;
using namespace std::chrono_literals;
using enum mpvx::plugin::PluginState;

namespace {

const Supervisor::Time t0{};

enum class From { Off, StoppedOn, BlockedOn, StartingOn, ReadyOn, BackoffOn, FailedOn, StoppingOn };

Supervisor make(From f) {
    Supervisor s(f != From::Off, /*failed_before=*/f == From::FailedOn);
    switch (f) {
        case From::Off:
        case From::StoppedOn:
        case From::FailedOn:
            break;
        case From::BlockedOn:
            s.on(Event::Block, t0);
            break;
        case From::StartingOn:
        case From::ReadyOn:
        case From::BackoffOn:
        case From::StoppingOn:
            s.on(Event::Activate, t0);
            if (f == From::ReadyOn) s.on(Event::InitReply, t0);
            if (f == From::BackoffOn) s.on(Event::Exited, t0);
            // "Stopping" with nothing planned afterwards: turned off, then on again.
            if (f == From::StoppingOn) {
                s.on(Event::Disable, t0);
                s.on(Event::Enable, t0);
            }
            break;
    }
    return s;
}

// What a plugin does once its process is gone.
PluginState after_exit(Supervisor s) { return s.on(Event::Exited, t0).state; }

} // namespace

TEST_CASE("Supervisor: every state and event of the table", "[plugin][supervisor]") {
    struct Cell {
        PluginState state;
        bool spawn{false};
        bool stop{false};
        std::optional<PluginState> then{};  // after the exit, for Stopping
    };
    const Cell off{Stopped};
    const Cell starts{Starting, true};
    const auto stays = [](PluginState s) { return Cell{s}; };
    const auto stops_then = [](PluginState s) { return Cell{Stopping, false, true, s}; };
    const auto stopping_then = [](PluginState s) { return Cell{Stopping, false, false, s}; };

    struct Row {
        Event e;
        std::vector<Cell> cells;  // Off, Stopped, Blocked, Starting, Ready, Backoff, Failed, Stopping
    };
    const std::vector<Row> table{
        {Event::Activate, {off, starts, stays(Blocked), stays(Starting), stays(Ready), stays(Backoff), stays(Failed), stopping_then(Starting)}},
        {Event::InitReply, {off, stays(Stopped), stays(Blocked), stays(Ready), stays(Ready), stays(Backoff), stays(Failed), stopping_then(Stopped)}},
        {Event::Exited, {off, stays(Stopped), stays(Blocked), stays(Backoff), stays(Backoff), stays(Backoff), stays(Failed), stays(Stopped)}},
        {Event::Fault, {off, stays(Stopped), stays(Blocked), stays(Backoff), stays(Backoff), stays(Backoff), stays(Failed), stays(Stopped)}},
        {Event::BackoffOver, {off, stays(Stopped), stays(Blocked), stays(Starting), stays(Ready), starts, stays(Failed), stopping_then(Stopped)}},
        {Event::Disable, {off, off, off, stops_then(Stopped), stops_then(Stopped), off, off, stopping_then(Stopped)}},
        {Event::Enable, {stays(Stopped), stays(Stopped), stays(Blocked), stays(Starting), stays(Ready), stays(Backoff), stays(Failed), stopping_then(Stopped)}},
        {Event::Restart, {off, starts, stays(Blocked), stops_then(Starting), stops_then(Starting), starts, starts, stopping_then(Starting)}},
        {Event::NewVersion, {off, stays(Stopped), stays(Blocked), stops_then(Starting), stops_then(Starting), starts, starts, stopping_then(Starting)}},
        {Event::Block, {off, stays(Blocked), stays(Blocked), stops_then(Blocked), stops_then(Blocked), stays(Blocked), stays(Blocked), stopping_then(Blocked)}},
        {Event::Unblock, {off, stays(Stopped), stays(Stopped), stays(Starting), stays(Ready), stays(Backoff), stays(Failed), stopping_then(Stopped)}},
        {Event::Quit, {off, stays(Stopped), stays(Stopped), stops_then(Stopped), stops_then(Stopped), stays(Stopped), stays(Stopped), stopping_then(Stopped)}},
    };
    for (const Row& row : table) {
        for (int f = 0; f < 8; ++f) {
            INFO("event " << static_cast<int>(row.e) << ", from " << f);
            const Cell& want = row.cells[static_cast<std::size_t>(f)];
            Supervisor s = make(static_cast<From>(f));
            const Step got = s.on(row.e, t0);
            REQUIRE(got.state == want.state);
            REQUIRE(s.state() == want.state);
            REQUIRE(got.spawn == want.spawn);
            REQUIRE(got.begin_stop == want.stop);
            const bool fails = (row.e == Event::Exited || row.e == Event::Fault) &&
                               (f == static_cast<int>(From::StartingOn) || f == static_cast<int>(From::ReadyOn));
            REQUIRE(got.backoff.has_value() == fails);
            if (want.then) REQUIRE(after_exit(s) == *want.then);
        }
    }
}

TEST_CASE("Supervisor: a plugin that is turned off doesn't start", "[plugin][supervisor]") {
    for (const Event e : {Event::Activate, Event::Restart, Event::NewVersion, Event::BackoffOver}) {
        Supervisor off(false);
        REQUIRE_FALSE(off.on(e, t0).spawn);
    }
    REQUIRE(Supervisor(true).on(Event::Activate, t0).spawn);

    // Turned off during the delay after a crash: the delay ends without a start.
    Supervisor s(true);
    s.on(Event::Activate, t0);
    s.on(Event::Exited, t0);
    s.on(Event::Disable, t0);
    REQUIRE_FALSE(s.enabled());
    REQUIRE(s.on(Event::BackoffOver, t0 + 1s) == Step{});
    s.on(Event::Enable, t0);
    REQUIRE(s.enabled());
    REQUIRE(s.on(Event::Activate, t0 + 2s).spawn);

    // "Again" is dropped when it is turned off while stopping.
    Supervisor r(true);
    r.on(Event::Activate, t0);
    r.on(Event::Restart, t0);
    r.on(Event::Disable, t0);
    REQUIRE(r.on(Event::Exited, t0) == Step{});
}

TEST_CASE("Supervisor: nothing starts while mpvx quits", "[plugin][supervisor]") {
    for (const Event e : {Event::Activate, Event::Restart, Event::NewVersion, Event::Enable}) {
        Supervisor s(true);
        s.on(Event::Activate, t0);
        s.on(Event::Quit, t0);
        s.on(e, t0);
        REQUIRE(s.on(Event::Exited, t0) == Step{});
        REQUIRE_FALSE(s.on(e, t0).spawn);
        REQUIRE_FALSE(s.on(Event::Activate, t0).spawn);
    }
}

TEST_CASE("Supervisor: delays after failures", "[plugin][supervisor]") {
    // Four crashes: 1, 2, 4, 8 s. The fifth within five minutes gives up.
    Supervisor s(true);
    auto now = t0;
    REQUIRE(s.on(Event::Activate, now).spawn);
    for (const auto delay : {1s, 2s, 4s, 8s}) {
        const Step step = s.on(Event::Exited, now);
        REQUIRE(step.state == Backoff);
        REQUIRE(step.backoff == std::chrono::milliseconds(delay));
        now += delay;
        REQUIRE(s.on(Event::BackoffOver, now).spawn);
        s.on(Event::InitReply, now);
        now += 59s;  // not long enough to count as stable
    }
    REQUIRE(s.on(Event::Fault, now) == Step{.state = Failed});
    REQUIRE_FALSE(s.on(Event::Activate, now).spawn);

    // Restart forgets the failures.
    REQUIRE(s.on(Event::Restart, now).spawn);
    REQUIRE(s.on(Event::Exited, now).backoff == 1s);
}

TEST_CASE("Supervisor: 60 s without a failure bring the delay back to 1 s", "[plugin][supervisor]") {
    Supervisor s(true);
    auto now = t0;
    s.on(Event::Activate, now);
    REQUIRE(s.on(Event::Exited, now).backoff == 1s);
    s.on(Event::BackoffOver, now);
    REQUIRE(s.on(Event::Exited, now).backoff == 2s);
    s.on(Event::BackoffOver, now);
    s.on(Event::InitReply, now);
    now += 60s;
    REQUIRE(s.on(Event::Exited, now).backoff == 1s);
}

TEST_CASE("Supervisor: the fifth failure counts up to five minutes after the first", "[plugin][supervisor]") {
    for (const bool late : {false, true}) {
        Supervisor s(true);
        s.on(Event::Activate, t0);
        s.on(Event::Exited, t0);
        for (int i = 1; i < 4; ++i) {
            s.on(Event::BackoffOver, t0 + 10s * i);
            REQUIRE(s.on(Event::Exited, t0 + 10s * i).state == Backoff);
        }
        s.on(Event::BackoffOver, t0 + 1min);
        const auto fifth = t0 + 5min + (late ? 1ms : 0ms);
        REQUIRE(s.on(Event::Exited, fifth).state == (late ? Backoff : Failed));
    }
}

TEST_CASE("Supervisor: given up in an earlier session", "[plugin][supervisor]") {
    REQUIRE(Supervisor(true, true).state() == Failed);
    REQUIRE(Supervisor(false, true).state() == Stopped);
    Supervisor s(true, true);
    s.on(Event::Disable, t0);
    s.on(Event::Enable, t0);
    REQUIRE(s.on(Event::Activate, t0).spawn);  // turning it off and on starts over
}
