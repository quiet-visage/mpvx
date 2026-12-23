#pragma once

// A plugin's process and its pipes (docs/plugin-system-spec.md §3.3, §5.5, §6). Belongs to
// T9: created, used and destroyed there, because bwrap ends with the thread that started it.

#include "plugin/loop.hpp"
#include "plugin/outbox.hpp"

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mpvx::plugin {

// Lets `rate` lines per second through, and bursts of `burst`.
class LineLimiter {
public:
    using Time = std::chrono::steady_clock::time_point;
    LineLimiter(double rate, double burst, Time now) : rate_(rate), burst_(burst), left_(burst), at_(now) {}
    void take(std::size_t lines, Time now);
    // How long to stop reading; zero if there is room.
    [[nodiscard]] std::chrono::milliseconds wait() const;

private:
    double rate_, burst_, left_;
    Time at_;
};

struct ProcessSpec {
    std::vector<std::string> argv;  // argv[0]: an absolute path
    std::vector<std::string> env;   // "NAME=value", all of it
    std::string folder;             // working folder; "" = mpvx's own
    // Kill the whole process group: without bwrap nothing else ends the plugin's children (§6.4).
    bool kill_group{false};
    // Instead of a program: code that runs on a thread of its own, see LinkedPlugin. It can't be
    // killed, only cut off.
    std::function<int(int socket)> linked{};
};

class Process {
public:
    struct Handlers {
        std::function<void(std::string_view)> on_output;     // stdout, in pieces of any size
        std::function<void()> on_output_end;                 // stdout was closed
        std::function<void(std::string_view)> on_log;        // stderr, in pieces of any size
        std::function<void(int code, int signal)> on_exit;   // last call; everything read before
        std::function<void()> on_hung;                       // the queue was full for too long
    };
    // The handlers may destroy the Process.
    [[nodiscard]] static std::expected<std::unique_ptr<Process>, std::string> start(Loop& loop, const ProcessSpec& spec, Handlers handlers,
                                                                                    double time_scale = 1.0);
    ~Process();  // kills it if it still runs
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    [[nodiscard]] bool send(std::string line);  // see Outbox::push()
    void send_state(std::string_view kind, std::string line);
    void send_reply(std::string line, bool counted = true);

    [[nodiscard]] bool full() const noexcept { return outbox_.full(); }
    [[nodiscard]] std::size_t uncounted() const noexcept { return outbox_.uncounted(); }  // replies it hasn't read

    void close_input();  // what is queued is still written, then the plugin sees the end of its input
    void kill();
    [[nodiscard]] pid_t pid() const noexcept { return pid_; }

private:
    struct Pipe {
        int fd{-1};
        bool paused{false};  // by the limiter
        LineLimiter limit;
        Loop::TimerId resume{0};
    };
    Process(Loop& loop, Handlers handlers, double time_scale);
    [[nodiscard]] std::string start_linked(const std::function<int(int)>& run);  // "" or why it failed
    void read_from(Pipe& p, const std::function<void(std::string_view)>& deliver, bool to_end);
    void close_pipe(Pipe& p);
    void update_reading(Pipe& p);
    void flush();
    void after_push();
    void exited();

    Loop& loop_;
    Handlers h_;
    double time_scale_;
    pid_t pid_{-1};
    int pidfd_{-1};  // or an eventfd, which the thread writes to at its end
    std::thread thread_;
    std::atomic<int> thread_result_{0};
    int in_{-1};
    bool group_{false};
    bool closing_{false};
    bool waiting_to_write_{false};
    Outbox outbox_;
    Pipe out_, err_;
    Loop::TimerId hung_{0};
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

} // namespace mpvx::plugin
