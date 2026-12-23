#pragma once

// A small cache of recent results: at most `max_entries`, the oldest dropped first.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::cloud {

// Not synchronized. Entries older than `max_age` are dropped by the next put(); find() still
// returns them unless asked for a fresher one.
template <typename T>
class RecentCache {
public:
    using Clock = std::chrono::steady_clock;

    explicit RecentCache(std::size_t max_entries, std::optional<Clock::duration> max_age = std::nullopt)
        : max_entries_(std::max<std::size_t>(1, max_entries)), max_age_(max_age) {}

    void put(std::string key, T value, Clock::time_point now = Clock::now()) {
        std::erase_if(entries_, [&](const Entry& e) { return e.key == key || (max_age_ && now - e.at >= *max_age_); });
        if (entries_.size() >= max_entries_) entries_.erase(entries_.begin());
        entries_.push_back({std::move(key), std::move(value), now});
    }

    [[nodiscard]] std::optional<T> find(std::string_view key) const {
        const auto it = std::ranges::find(entries_, key, &Entry::key);
        return it == entries_.end() ? std::nullopt : std::optional<T>(it->value);
    }
    [[nodiscard]] std::optional<T> find_fresh(std::string_view key, Clock::time_point now = Clock::now()) const {
        const auto it = std::ranges::find(entries_, key, &Entry::key);
        if (it == entries_.end() || (max_age_ && now - it->at >= *max_age_)) return std::nullopt;
        return it->value;
    }

    void erase(std::string_view key) {
        std::erase_if(entries_, [&](const Entry& e) { return e.key == key; });
    }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

private:
    struct Entry {
        std::string key;
        T value;
        Clock::time_point at;
    };
    std::size_t max_entries_;
    std::optional<Clock::duration> max_age_;
    std::vector<Entry> entries_;  // oldest first
};

} // namespace mpvx::cloud
