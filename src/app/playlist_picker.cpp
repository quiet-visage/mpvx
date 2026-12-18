#include "app/playlist_picker.hpp"

#include "mpvx/thread_check.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace mpvx::app {

namespace {

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c | 0x20) : c; }

bool icontains(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0; j < needle.size() && ok; ++j) ok = lower(hay[i + j]) == lower(needle[j]);
        if (ok) return true;
    }
    return false;
}

} // namespace

bool iequals(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && std::ranges::equal(a, b, [](char x, char y) { return lower(x) == lower(y); });
}

std::string format_video_count(std::size_t n) { return n == 1 ? std::string("1 video") : std::format("{} videos", n); }

std::string unique_playlist_name(std::string_view base, const std::vector<PlaylistSummary>& existing) {
    std::string result = normalize_playlist_name(base).value_or("Playlist");
    auto taken = [&](std::string_view name) {
        return std::ranges::any_of(existing, [&](const PlaylistSummary& p) { return iequals(p.name, name); });
    };
    if (taken(result)) {
        const std::string root = result;
        for (int n = 2; n < 10000; ++n) {
            std::string candidate = std::format("{} {}", root, n);
            if (!taken(candidate)) {
                result = std::move(candidate);
                break;
            }
        }
    }
    return result;
}

void PlaylistPickerModel::reset(std::vector<PlaylistSummary> playlists, std::unordered_set<std::string> containing,
                                std::string suggested_name) {
    MPVX_ASSERT_GUI_THREAD();
    all_.clear();
    for (auto& p : playlists) {
        if (p.read_only) continue;  // a newer-format playlist can't be written (§5.2)
        all_.push_back(PickerRow{PickerRow::Kind::Playlist, p.id, std::move(p.name), p.count, containing.contains(p.id)});
    }
    suggested_ = std::move(suggested_name);
    filter_.clear();
    rebuild();
}

void PlaylistPickerModel::set_filter(std::string_view text) {
    MPVX_ASSERT_GUI_THREAD();
    filter_ = std::string(text);
    rebuild();
}

void PlaylistPickerModel::rebuild() {
    rows_.clear();
    auto trimmed = normalize_playlist_name(filter_);
    const std::string needle = trimmed.value_or(std::string());
    bool exact = false;
    for (const auto& r : all_) {
        if (!icontains(r.name, needle)) continue;
        exact = exact || (trimmed && iequals(r.name, *trimmed));
        rows_.push_back(r);
    }
    // Typed text that names no playlist exactly: offer to create it (§5.3).
    if (trimmed && !exact) rows_.push_back(PickerRow{PickerRow::Kind::Create, {}, *trimmed, 0, false});
    selected_ = rows_.empty() ? -1 : 0;
}

void PlaylistPickerModel::move(int delta) {
    MPVX_ASSERT_GUI_THREAD();
    if (rows_.empty()) return;
    selected_ = std::clamp(selected_ + delta, 0, static_cast<int>(rows_.size()) - 1);
}

PickerActivation PlaylistPickerModel::for_row(const PickerRow& r) const {
    if (r.kind == PickerRow::Kind::Create) return PickerActivation{PickerActivation::Kind::Create, {}, r.name};
    return PickerActivation{r.contains ? PickerActivation::Kind::AddDuplicate : PickerActivation::Kind::Add, r.id, {}};
}

PickerActivation PlaylistPickerModel::create_or_add(std::string_view name) const {
    auto clean = normalize_playlist_name(name);
    if (!clean) return {};
    for (const auto& r : all_) {
        if (iequals(r.name, *clean)) return for_row(r);
    }
    return PickerActivation{PickerActivation::Kind::Create, {}, std::move(*clean)};
}

PickerActivation PlaylistPickerModel::activate() const {
    if (selected_ >= 0 && static_cast<std::size_t>(selected_) < rows_.size()) {
        return for_row(rows_[static_cast<std::size_t>(selected_)]);
    }
    if (all_.empty() && filter_.empty()) return create_or_add(suggested_);
    return {};
}

PickerActivation PlaylistPickerModel::activate_row(std::size_t index) const {
    return index < rows_.size() ? for_row(rows_[index]) : PickerActivation{};
}

PickerActivation PlaylistPickerModel::activate_field() const {
    return create_or_add(normalize_playlist_name(filter_) ? std::string_view(filter_) : std::string_view(suggested_));
}

} // namespace mpvx::app
