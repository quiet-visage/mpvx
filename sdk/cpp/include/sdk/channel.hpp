#pragma once

// The plugin protocol's lines and messages (docs/plugin-system-spec.md §5.1–§5.3), shared by mpvx
// and plugins written in C++. JSON-RPC 2.0, one object per line.

#include "mpvx/plugin.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxLineBytes = 4u << 20;  // without the newline
inline constexpr std::int64_t kMaxIntegerId = (std::int64_t{1} << 53) - 1;
inline constexpr std::size_t kMaxStringId = 64;
inline constexpr std::size_t kMaxUnanswered = 64;       // requests one side may have waiting
inline constexpr std::size_t kMaxUserMessage = 300;     // characters
inline constexpr std::size_t kMaxBrokenMessages = 10;   // the tenth within a minute is a fault
inline constexpr std::chrono::seconds kBrokenMessageWindow{60};

using RequestId = std::variant<std::int64_t, std::string>;

struct Request {
    RequestId id;
    std::string method;
    Json params;  // "" if absent
    friend bool operator==(const Request&, const Request&) = default;
};
struct Notification {
    std::string method;
    Json params;
    friend bool operator==(const Notification&, const Notification&) = default;
};
struct Reply {
    RequestId id;
    std::expected<Json, Error> outcome;  // `"result": null` gives "null"
    friend bool operator==(const Reply&, const Reply&) = default;
};
using Message = std::variant<Request, Notification, Reply>;

// Not a message, but no fault either: a line that doesn't start with '{' (a leftover print()), or
// a reply that answers nothing.
struct LogLine {
    std::string text;
};
// Answered with an error, and counts as a fault.
struct BadLine {
    ErrorCode code{ErrorCode::ParseError};
    std::optional<RequestId> id;
    std::string message;
};
using Decoded = std::variant<Message, LogLine, BadLine>;

[[nodiscard]] Decoded decode_line(std::string_view line);
[[nodiscard]] std::string encode(const Message& m);  // ends in exactly one '\n'
[[nodiscard]] std::string encode_error(const std::optional<RequestId>& id, const Error& e);

// Cuts `s` to `max` characters, the last one being "…", never inside a character.
[[nodiscard]] std::string truncate_chars(std::string_view s, std::size_t max);
// Replaces invalid UTF-8 with U+FFFD (log lines).
[[nodiscard]] std::string to_valid_utf8(std::string_view s);

// Cuts a byte stream into lines, without their newline. Lines that are empty or only spaces are
// dropped.
class LineSplitter {
public:
    // Appends every complete line. False once a line is longer than kMaxLineBytes; the stream is
    // unusable from then on.
    [[nodiscard]] bool feed(std::string_view bytes, std::vector<std::string>& lines);
    [[nodiscard]] bool finish(std::vector<std::string>& lines);  // end of stream

private:
    std::string partial_;
    bool broken_{false};
};

// One side of a conversation: numbers its requests, matches replies, keeps deadlines, and answers
// what can't be delivered. No threads and no clock of its own: the owner calls every method on
// one thread, feeds it bytes, and calls tick() at next_deadline().
class Channel {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Outcome = std::expected<Json, Error>;
    using OnReply = std::function<void(Outcome)>;

    struct Handlers {
        std::function<void(std::string line)> send;           // a complete line for the other side
        std::function<void(Request)> on_request;              // answer with reply(), now or later
        std::function<void(Notification)> on_notification;    // except "cancel"
        std::function<void(const RequestId&)> on_cancel;      // for a request not answered yet
        std::function<void(std::string_view text)> on_log;
        std::function<void(std::string_view problem)> on_invalid;  // a line that isn't a valid message
        std::function<void(std::string_view reason)> on_fault;  // protocol fault: stop the other side
    };
    explicit Channel(Handlers handlers) : h_(std::move(handlers)) {}

    // The reply arrives exactly once: the other side's, or Unavailable at the deadline or in close().
    std::int64_t request(std::string method, Json params, OnReply on_reply, std::optional<Time> deadline = std::nullopt);
    void notify(std::string method, Json params);
    // Asks the other side to give up. Its reply still comes through on_reply.
    void cancel(std::int64_t id);
    // Ignored if the request was answered already.
    void reply(const RequestId& id, const Outcome& outcome);

    void feed(std::string_view bytes, Time now);
    void finish(Time now);  // end of the other side's output
    // Fails every request that waits for a reply. Nothing is sent or delivered afterwards.
    void close(const Error& reason);

    [[nodiscard]] std::optional<Time> next_deadline() const;
    // Fails overdue requests with Unavailable, after sending "cancel" for them.
    void tick(Time now);
    // Deadlines missed one after the other since the last reply (§6.3: three mean the plugin hangs).
    [[nodiscard]] int missed_deadlines() const noexcept { return missed_; }
    [[nodiscard]] std::size_t unanswered() const noexcept { return incoming_.size(); }

private:
    struct Pending {
        OnReply on_reply;
        std::optional<Time> deadline;
    };
    void handle_lines(std::vector<std::string>& lines, Time now);
    void handle(Message m);
    void fault(std::string_view reason);

    Handlers h_;
    LineSplitter splitter_;
    std::int64_t next_id_{1};
    std::map<std::int64_t, Pending> pending_;  // ours
    std::set<RequestId> incoming_;             // theirs, not answered yet
    std::deque<Time> broken_;
    int missed_{0};
    std::int64_t next_miss_{0};  // requests before this one don't count as another miss
    bool faulted_{false};
    bool closed_{false};
};

} // namespace mpvx::plugin
