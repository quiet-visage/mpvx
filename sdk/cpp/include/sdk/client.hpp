#pragma once

// A plugin's side of the conversation with mpvx (docs/plugin-system-spec.md §5), for plugins
// written in C++. One thread runs run(), which reads the messages and hands them to the handlers.
// Every other method can be called from any thread.

#include "sdk/channel.hpp"
#include "sdk/transport.hpp"

#include <atomic>
#include <chrono>
#include <expected>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::sdk {

class Client {
public:
    using Json = plugin::Json;
    using Outcome = plugin::Channel::Outcome;
    struct Handlers {
        // Both on the thread of run(), so they must be quick. Every request is answered once, with
        // reply(); one that mpvx has cancelled was answered already, and reply() ignores the rest.
        std::function<void(plugin::Request)> on_request;
        std::function<void(plugin::Notification)> on_notification;
        // mpvx doesn't wait for this answer any more. For work that can be ended early.
        std::function<void(const plugin::RequestId&)> on_cancel{};
    };
    Client(Transport& transport, Handlers handlers);

    // Until mpvx closes the connection or stop() is called. Then nothing waits any more: every
    // open call() has failed with Unavailable.
    void run();
    void stop() { transport_.close(); }

    // Asks mpvx, and waits for its answer. Not on the thread of run(): the answer couldn't arrive.
    [[nodiscard]] Outcome call(std::string method, Json params, std::chrono::milliseconds timeout = std::chrono::seconds(30));
    // The same without waiting. `done` is called on the thread of run(), or on this one if the
    // connection is closed. It may be empty.
    void send(std::string method, Json params, std::function<void(Outcome)> done = {});
    void reply(const plugin::RequestId& id, const Outcome& outcome);
    void notify(std::string method, Json params);  // has no answer

private:
    void flush(std::unique_lock<std::mutex>& lock);
    void deliver(std::unique_lock<std::mutex>& lock);

    Transport& transport_;
    const Handlers h_;
    std::mutex mu_;                          // of everything below
    plugin::Channel channel_;
    std::string out_;                        // not written yet
    bool writing_{false};                    // a thread is in transport_.write()
    bool closed_{false};
    std::vector<std::function<void()>> todo_;  // on the thread of run(), once mu_ is free
};

} // namespace mpvx::sdk
