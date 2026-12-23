// T9's loop and a plugin's process (docs/plugin-system-spec.md §3.3, §5.5, §6.4), with real ones.
#include "plugin/loop.hpp"
#include "plugin/process.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace mpvx::plugin;
using namespace mpvx::test;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

// A shell script as a plugin. Everything it does is collected; created and destroyed on the loop.
struct Script {
    Loop& loop;
    std::mutex mu;
    std::string out, log, error;
    int ended{0};  // stdout closed
    bool hung{false};
    std::optional<std::pair<int, int>> exit;  // code, signal
    std::atomic<pid_t> pid{0};
    std::unique_ptr<Process> process;

    Script(Loop& l, std::string text, bool kill_group = false, double time_scale = 1.0) : loop(l) {
        on_loop([&] {
            ProcessSpec spec;
            spec.argv = {"/bin/sh", "-c", std::move(text)};
            spec.env = {"PATH=/usr/bin:/bin", "ONLY=this"};
            spec.kill_group = kill_group;
            Process::Handlers h;
            h.on_output = [this](std::string_view s) { std::lock_guard lock(mu); out += s; };
            h.on_log = [this](std::string_view s) { std::lock_guard lock(mu); log += s; };
            h.on_output_end = [this] { std::lock_guard lock(mu); ++ended; };
            h.on_hung = [this] { std::lock_guard lock(mu); hung = true; };
            h.on_exit = [this](int code, int signal) { std::lock_guard lock(mu); exit = {code, signal}; };
            auto p = Process::start(loop, spec, std::move(h), time_scale);
            if (p) {
                process = std::move(*p);
                pid = process->pid();
            } else {
                error = p.error();
            }
        });
    }
    ~Script() {
        on_loop([&] { process.reset(); });
    }
    template <class F>
    void on_loop(F&& f) {
        std::promise<void> done;
        loop.post([&] { f(); done.set_value(); });
        done.get_future().wait();
    }
    template <class F>
    bool wait(F&& f, std::chrono::milliseconds limit = 5s) {
        return wait_until([&] { std::lock_guard lock(mu); return f(); }, limit);
    }
};

[[nodiscard]] bool runs(pid_t pid) { return ::kill(pid, 0) == 0; }

} // namespace

TEST_CASE("Loop: tasks in order, timers in time, stop() runs what was posted", "[plugin][loop]") {
    std::vector<int> ran;
    {
        Loop loop;
        REQUIRE_FALSE(loop.on_loop());
        loop.post([&] {
            REQUIRE(loop.on_loop());
            const auto now = Clock::now();
            loop.at(now + 30ms, [&] { ran.push_back(3); });
            const auto never = loop.at(now + 10ms, [&] { ran.push_back(99); });
            loop.at(now + 10ms, [&] { ran.push_back(2); });
            loop.cancel(never);
            loop.cancel(0);
            loop.cancel(12345);
            loop.post([&] { ran.push_back(1); });
            ran.push_back(0);
        });
        std::this_thread::sleep_for(80ms);
        for (int i = 4; i < 100; ++i) loop.post([&, i] { ran.push_back(i); });
        loop.stop();
        loop.post([&] { ran.push_back(-1); });  // too late
    }
    REQUIRE(ran.size() == 100);
    REQUIRE(std::ranges::is_sorted(ran));
}

TEST_CASE("Loop: a descriptor can be dropped while its events are being handled", "[plugin][loop]") {
    int a[2], b[2];
    REQUIRE(::pipe(a) == 0);
    REQUIRE(::pipe(b) == 0);
    std::atomic<int> calls{0};
    {
        Loop loop;
        // Both are readable at once: whichever comes first drops the other.
        REQUIRE(::write(a[1], "x", 1) == 1);
        REQUIRE(::write(b[1], "x", 1) == 1);
        loop.post([&] {
            for (const int fd : {a[0], b[0]}) {
                loop.watch(fd, 1 /*EPOLLIN*/, [&](std::uint32_t) {
                    ++calls;
                    loop.unwatch(a[0]);
                    loop.unwatch(b[0]);
                });
            }
        });
        REQUIRE(wait_until([&] { return calls > 0; }));
        std::this_thread::sleep_for(20ms);
    }
    REQUIRE(calls == 1);
    for (const int fd : {a[0], a[1], b[0], b[1]}) ::close(fd);
}

TEST_CASE("Worker: tasks one after another; stop() finishes what was posted", "[plugin][loop]") {
    std::atomic<int> done{0};
    Worker worker;
    worker.post([&] { std::this_thread::sleep_for(30ms); ++done; });
    REQUIRE(wait_until([&] { return done == 1; }));
    worker.post([&] { std::this_thread::sleep_for(50ms); ++done; });
    worker.post([&] { ++done; });  // saving a file, say
    worker.stop();
    REQUIRE(done == 3);
    worker.post([&] { ++done; });  // too late
    std::this_thread::sleep_for(10ms);
    REQUIRE(done == 3);
}

TEST_CASE("LineLimiter: bursts pass, then the rate holds", "[plugin][process]") {
    const Clock::time_point t0{};
    LineLimiter l(500, 2000, t0);
    l.take(2000, t0);
    REQUIRE(l.wait() == 0ms);
    l.take(500, t0);
    REQUIRE(l.wait() == 1000ms);
    l.take(0, t0 + 1s);
    REQUIRE(l.wait() == 0ms);
    l.take(0, t0 + 1h);
    l.take(2001, t0 + 1h);  // never more than one burst saved up
    REQUIRE(l.wait() == 2ms);
}

TEST_CASE("Process: talks over its pipes and reports its exit after its last words", "[plugin][process]") {
    Loop loop;
    Script s(loop, "echo \"$ONLY $HOME.\"; echo oops >&2; read line; echo \"got $line\"; ls /proc/self/fd | wc -l; echo last; exit 7");
    REQUIRE(s.error.empty());
    s.on_loop([&] { REQUIRE(s.process->send("hello\n")); });
    REQUIRE(s.wait([&] { return s.exit.has_value(); }));
    REQUIRE(*s.exit == std::pair(7, 0));
    REQUIRE(s.out == "this .\ngot hello\n4\nlast\n");  // 0, 1, 2 and ls's own: nothing of mpvx's
    REQUIRE(s.log == "oops\n");
    s.on_loop([&] { (void)s.process->send("late\n"); });  // no crash, no SIGPIPE
}

TEST_CASE("Process: what can't be started is an error, not a crash", "[plugin][process]") {
    Loop loop;
    std::promise<std::string> error;
    loop.post([&] {
        auto p = Process::start(loop, {.argv = {"/does/not/exist"}, .env = {}, .folder = {}, .kill_group = false}, {});
        error.set_value(p ? "started" : p.error());
    });
    REQUIRE(error.get_future().get().contains("/does/not/exist"));
}

TEST_CASE("Process: killed, or stopped by closing its input", "[plugin][process]") {
    Loop loop;
    Script stuck(loop, "trap '' TERM INT; while :; do sleep 0.05; done");
    stuck.on_loop([&] { stuck.process->close_input(); });
    std::this_thread::sleep_for(50ms);
    REQUIRE(runs(stuck.pid));
    stuck.on_loop([&] { stuck.process->kill(); });
    REQUIRE(stuck.wait([&] { return stuck.exit.has_value(); }));
    REQUIRE(*stuck.exit == std::pair(0, SIGKILL));

    Script polite(loop, "while read line; do echo \"$line\"; done; echo bye");
    polite.on_loop([&] {
        REQUIRE(polite.process->send("one\n"));
        polite.process->close_input();
        REQUIRE_FALSE(polite.process->send("two\n"));
    });
    REQUIRE(polite.wait([&] { return polite.exit.has_value(); }));
    REQUIRE(polite.out == "one\nbye\n");
}

TEST_CASE("Process: destroying it ends it; its group too when nothing else would", "[plugin][process]") {
    Loop loop;
    pid_t pid = 0, child = 0;
    {
        Script s(loop, "sleep 60 & echo $!; wait", true);
        REQUIRE(s.wait([&] { return s.out.ends_with('\n'); }));
        pid = s.pid;
        child = static_cast<pid_t>(std::stol(s.out));
        REQUIRE(runs(child));
    }
    REQUIRE_FALSE(runs(pid));
    // The orphan is a zombie until PID 1 collects it, which some containers' PID 1 doesn't do.
    REQUIRE(wait_until([&] { return !runs(child) || read_text("/proc/" + std::to_string(child) + "/stat").contains(") Z "); }));
}

TEST_CASE("Process: closing stdout while it still runs is reported", "[plugin][process]") {
    Loop loop;
    Script s(loop, "echo x; exec >&-; sleep 60");
    REQUIRE(s.wait([&] { return s.ended == 1; }));
    REQUIRE(s.out == "x\n");
    REQUIRE_FALSE(s.exit);
}

TEST_CASE("Process: a noisy plugin has to wait, and nothing is lost", "[plugin][process]") {
    Loop loop;
    const auto start = Clock::now();
    Script s(loop, "i=0; while [ $i -lt 2600 ]; do echo $i; i=$((i+1)); done");
    REQUIRE(s.wait([&] { return s.exit.has_value(); }, 10s));
    const auto took = Clock::now() - start;
    REQUIRE(std::ranges::count(s.out, '\n') == 2600);
    REQUIRE(s.out.ends_with("2599\n"));
    // Whatever is left in the pipe when it exits is read at once, so the time is only a lower bound
    // for the lines that didn't fit into it. 2 600 short lines do fit: this checks correctness.
    REQUIRE(took < 9s);
    Script flood(loop, "while :; do echo aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa; done");
    std::this_thread::sleep_for(700ms);
    std::lock_guard lock(flood.mu);
    // The burst, what one read can add to it (64 KiB), and 0.7 s at 500 per second.
    REQUIRE(std::ranges::count(flood.out, '\n') <= 2000 + 1024 + 1024 + 500);
    REQUIRE(std::ranges::count(flood.out, '\n') >= 2000);
}

TEST_CASE("Process: a plugin that doesn't read is reported as hung", "[plugin][process]") {
    Loop loop;
    Script s(loop, "sleep 60", false, 0.05);  // 5 s → 0.25 s
    s.on_loop([&] {
        const std::string line(100'000, 'x');
        int accepted = 0;
        while (accepted < 100 && s.process->send(line + "\n")) ++accepted;
        REQUIRE(accepted >= 10);  // 1 MiB, and what the socket takes
        REQUIRE(accepted < 40);
    });
    REQUIRE_FALSE(s.hung);
    REQUIRE(s.wait([&] { return s.hung; }, 2s));
    REQUIRE_FALSE(s.exit);  // killing it is the host's decision

    Script reads(loop, "cat > /dev/null", false, 0.05);
    reads.on_loop([&] {
        const std::string line(100'000, 'x');
        for (int i = 0; i < 200; ++i) (void)reads.process->send(line + "\n");
    });
    std::this_thread::sleep_for(500ms);
    REQUIRE_FALSE(reads.hung);
}
