#include "sdk/client.hpp"

#include <future>
#include <memory>
#include <string_view>
#include <utility>

namespace mpvx::sdk {

using plugin::Channel;
using plugin::ErrorCode;

Client::Client(Transport& transport, Handlers handlers)
    : transport_(transport),
      h_(std::move(handlers)),
      // All of these are called with mu_ held.
      channel_({
          .send = [this](std::string line) { out_ += line; },
          .on_request = [this](plugin::Request r) { todo_.push_back([this, r = std::move(r)] { h_.on_request(r); }); },
          .on_notification = [this](plugin::Notification n) { todo_.push_back([this, n = std::move(n)] { h_.on_notification(n); }); },
          .on_cancel =
              [this](const plugin::RequestId& id) {
                  // The work goes on, but nobody waits for its result.
                  channel_.reply(id, plugin::fail(ErrorCode::Cancelled, "cancelled"));
                  if (h_.on_cancel) todo_.push_back([this, id] { h_.on_cancel(id); });
              },
          // mpvx has a log of what it couldn't use, and of answers that came too late.
          .on_log = [](std::string_view) {},
          .on_invalid = [](std::string_view) {},
          .on_fault = [this](std::string_view) { transport_.close(); },  // nothing after this can be trusted
      }) {}

// One thread writes at a time, and takes along what others add meanwhile. So lines never mix, and
// nobody holds the lock while mpvx is slow to read.
void Client::flush(std::unique_lock<std::mutex>& lock) {
    if (writing_) return;
    writing_ = true;
    while (!out_.empty()) {
        const std::string bytes = std::exchange(out_, {});
        lock.unlock();
        const bool ok = transport_.write(bytes);
        lock.lock();
        if (!ok) out_.clear();  // the end of the input follows
    }
    writing_ = false;
}

// In the order in which they came, without the lock.
void Client::deliver(std::unique_lock<std::mutex>& lock) {
    flush(lock);
    while (!todo_.empty()) {
        const auto todo = std::exchange(todo_, {});
        lock.unlock();
        for (const auto& f : todo) f();
        lock.lock();
    }
}

void Client::run() {
    while (const auto bytes = transport_.read()) {
        std::unique_lock lock(mu_);
        channel_.feed(*bytes, Channel::Clock::now());
        deliver(lock);
    }
    std::unique_lock lock(mu_);
    closed_ = true;
    channel_.close(plugin::fail(ErrorCode::Unavailable, "mpvx has closed the connection").error());
    deliver(lock);
}

Client::Outcome Client::call(std::string method, Json params, std::chrono::milliseconds timeout) {
    // Shared: the answer may come after the wait has ended.
    const auto answer = std::make_shared<std::promise<Outcome>>();
    auto result = answer->get_future();
    std::int64_t id = 0;
    {
        std::unique_lock lock(mu_);
        if (closed_) return plugin::fail(ErrorCode::Unavailable, "mpvx has closed the connection");
        id = channel_.request(std::move(method), std::move(params), [answer](Outcome o) { answer->set_value(std::move(o)); });
        flush(lock);
    }
    if (result.wait_for(timeout) == std::future_status::ready) return result.get();
    std::unique_lock lock(mu_);
    channel_.cancel(id);
    flush(lock);
    return plugin::fail(ErrorCode::Unavailable, "mpvx didn't answer in time");
}

void Client::send(std::string method, Json params, std::function<void(Outcome)> done) {
    std::unique_lock lock(mu_);
    if (closed_) {
        lock.unlock();
        if (done) done(plugin::fail(ErrorCode::Unavailable, "mpvx has closed the connection"));
        return;
    }
    (void)channel_.request(std::move(method), std::move(params), [this, done = std::move(done)](Outcome o) {
        if (done) todo_.push_back([done, o = std::move(o)] { done(o); });
    });
    flush(lock);
}

void Client::notify(std::string method, Json params) {
    std::unique_lock lock(mu_);
    if (closed_) return;
    channel_.notify(std::move(method), std::move(params));
    flush(lock);
}

void Client::reply(const plugin::RequestId& id, const Outcome& outcome) {
    std::unique_lock lock(mu_);
    if (closed_) return;
    channel_.reply(id, outcome);
    flush(lock);
}

} // namespace mpvx::sdk
