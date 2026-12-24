#pragma once

// Turns what the player reports into the events of docs/plugin-system-spec.md §5.6. Pure: it is
// given a state and a time.

#include "mpvx/media_state.hpp"
#include "mpvx/plugin.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

enum class PlayerEvent : uint8_t { File, Clock, Chapter, Tracks, Volume, Ended };
inline constexpr PlayerEvent kPlayerEvents[]{PlayerEvent::File, PlayerEvent::Clock, PlayerEvent::Chapter,
                                             PlayerEvent::Tracks, PlayerEvent::Volume, PlayerEvent::Ended};

[[nodiscard]] std::string_view event_name(PlayerEvent e) noexcept;  // "player.file"
[[nodiscard]] std::optional<PlayerEvent> player_event_from(std::string_view name) noexcept;

inline constexpr std::chrono::seconds kClockInterval{10};

// For a web address that has no title, mpv shows the end of the address, without its escapes. That can contain a key, or
// the whole address with a password. "" then, for plugins that may not see addresses (§5.6, I-28).
[[nodiscard]] std::string title_without_address(std::string_view path, const std::string& title);

class PlayerWatch {
public:
    using Time = std::chrono::steady_clock::time_point;

    struct Out {
        PlayerEvent event{PlayerEvent::File};
        Json params;
        Json params_with_path;  // for plugins with player.paths; "" = the same
        friend bool operator==(const Out&, const Out&) = default;
    };

    // What changed since the last call, in the order to send it.
    [[nodiscard]] std::vector<Out> update(MediaState next, Time now);
    // player.clock again, because kClockInterval has passed. Empty when nothing is open.
    [[nodiscard]] std::vector<Out> clock(Time now) const;

    // The current value, for a plugin that just started and for player.status. nullopt if there is
    // none: only `File` and `Volume` always have one.
    [[nodiscard]] std::optional<Out> current(PlayerEvent e, Time now) const;

    // The number of the open file, 0 if none. Not MediaState::load: mpv can also move on to the next
    // entry of an address that is a playlist by itself, and that is another file for a plugin.
    [[nodiscard]] std::uint64_t load() const noexcept { return state_.load ? load_ : 0; }
    [[nodiscard]] const MediaState& state() const noexcept { return state_; }

private:
    [[nodiscard]] Out ended(MediaEnd reason) const;

    MediaState state_;
    std::uint64_t load_{0};
    bool end_sent_{true};  // for load_
};

} // namespace mpvx::plugin
