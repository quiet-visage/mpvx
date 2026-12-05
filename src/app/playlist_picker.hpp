#pragma once

// The Add-to-playlist popover's list logic (docs/playlists-queue-spec.md §5.3): filtering, the
// virtual selection (keyboard focus stays in the name field), the "Create" row and what Enter
// does. Pure and GUI-free, so every rule is unit-tested.

#include "mpvx/playlists.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace mpvx::app {

struct PickerRow {
    enum class Kind : uint8_t { Playlist, Create };
    Kind kind{Kind::Playlist};
    std::string id;    // playlist id (Playlist rows)
    std::string name;  // playlist name, or the name to create
    std::size_t count = 0;
    bool contains = false;  // ✓: already holds the video (by media key)
    friend bool operator==(const PickerRow&, const PickerRow&) = default;
};

struct PickerActivation {
    enum class Kind : uint8_t { None, Add, AddDuplicate, Create };
    Kind kind{Kind::None};
    std::string id;    // Add / AddDuplicate
    std::string name;  // Create
    friend bool operator==(const PickerActivation&, const PickerActivation&) = default;
};

class PlaylistPickerModel {
public:
    // `playlists` newest first (PlaylistStore::list_by_changed); read-only ones are left out.
    void reset(std::vector<PlaylistSummary> playlists, std::unordered_set<std::string> containing,
               std::string suggested_name);
    void set_filter(std::string_view text);
    void move(int delta);  // Up / Down, clamped to the rows

    [[nodiscard]] const std::vector<PickerRow>& rows() const noexcept { return rows_; }
    [[nodiscard]] int selected() const noexcept { return selected_; }
    [[nodiscard]] const std::string& filter() const noexcept { return filter_; }
    [[nodiscard]] const std::string& suggested_name() const noexcept { return suggested_; }
    // No playlists at all: only the field shows, with "Name your first playlist".
    [[nodiscard]] bool empty_state() const noexcept { return all_.empty() && filter_.empty(); }

    // Enter: the selected row, or create the suggested name when there are no playlists yet.
    [[nodiscard]] PickerActivation activate() const;
    // A click on a row.
    [[nodiscard]] PickerActivation activate_row(std::size_t index) const;
    // The ↵ button on the field: create the typed name, or the suggested one when empty. A name
    // equal to an existing playlist's (ignoring case) adds to that playlist instead.
    [[nodiscard]] PickerActivation activate_field() const;

private:
    [[nodiscard]] PickerActivation for_row(const PickerRow& r) const;
    [[nodiscard]] PickerActivation create_or_add(std::string_view name) const;
    void rebuild();

    std::vector<PickerRow> all_;
    std::vector<PickerRow> rows_;
    std::string filter_;
    std::string suggested_;
    int selected_ = -1;
};

// "<base>", or "<base> 2", "<base> 3", ... when taken (case-insensitive). Empty base: "Playlist".
[[nodiscard]] std::string unique_playlist_name(std::string_view base, const std::vector<PlaylistSummary>& existing);
// "1 video" / "N videos".
[[nodiscard]] std::string format_video_count(std::size_t n);
[[nodiscard]] bool iequals(std::string_view a, std::string_view b) noexcept;

} // namespace mpvx::app
