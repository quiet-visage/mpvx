#pragma once

// What waits to be written to a plugin's stdin (docs/plugin-system-spec.md §5.5). Pure.

#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxOutbox = 1u << 20;       // bytes
inline constexpr std::chrono::seconds kOutboxPatience{5};  // full for this long = the plugin hangs

class Outbox {
public:
    using Time = std::chrono::steady_clock::time_point;

    // A request or an event. False, and nothing queued, if that would exceed kMaxOutbox and there is
    // something in front of it.
    [[nodiscard]] bool push(std::string line, Time now);
    // An event that makes an earlier one of the same kind pointless: that one is dropped unless a
    // part of it was written already. Always accepted: there are only a few kinds.
    void push_state(std::string_view kind, std::string line, Time now);
    // Always accepted: a request gets its reply. The host stops reading requests while full().
    // `counted`: false for the replies to player.read, which have their own limit (§10.6).
    void push_reply(std::string line, bool counted, Time now);

    [[nodiscard]] std::string_view front() const noexcept;  // the bytes to write next; "" = nothing
    void written(std::size_t bytes, Time now);

    [[nodiscard]] bool empty() const noexcept { return lines_.empty(); }
    [[nodiscard]] std::size_t uncounted() const noexcept { return uncounted_; }  // lines, not bytes
    // Also when the last refused line still wouldn't fit.
    [[nodiscard]] bool full() const noexcept { return counted_ >= kMaxOutbox || (refused_ > 0 && counted_ + refused_ > kMaxOutbox); }
    // A plugin that keeps it full for kOutboxPatience hangs.
    [[nodiscard]] std::optional<Time> full_since() const noexcept { return full_since_; }

private:
    struct Line {
        std::string text;
        std::string kind;  // "" = never replaced
        bool counted{true};
    };
    void add(Line line, Time now);
    void refresh(Time now);

    std::deque<Line> lines_;
    std::size_t offset_{0};   // written of the first line
    std::size_t counted_{0};  // bytes of the counted lines
    std::size_t uncounted_{0};
    std::size_t refused_{0};  // size of the last refused line, until it would fit
    std::optional<Time> full_since_;
};

} // namespace mpvx::plugin
