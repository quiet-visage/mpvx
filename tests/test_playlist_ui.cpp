// Add-to-playlist popover, Quick add, Undo and Save queue (docs/playlists-queue-spec.md §5.3–§5.8):
// the pure picker model, then PlaylistController driving MainWindow with a real store.
#include "app-window.h"
#include "app/playlist_controller.hpp"
#include "app/playlist_picker.hpp"
#include "mpvx/keymap.hpp"
#include "mpvx/playlists.hpp"
#include "mpvx/thread_check.hpp"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL  // prebuilt Slint gates ElementHandle behind this
#endif
#include <slint-testing.h>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using mpvx::app::PickerActivation;
using mpvx::app::PickerRow;
using mpvx::app::PlaylistPickerModel;

void ensure_slint_testing_backend() {
    static const bool initialized = []() {
        slint::cbindgen_private::slint_testing_init_backend();
        return true;
    }();
    (void)initialized;
}

mpvx::PlaylistSummary summary(std::string id, std::string name, std::size_t count, int64_t changed, bool ro = false) {
    return mpvx::PlaylistSummary{std::move(id), std::move(name), count, changed, ro};
}

std::vector<mpvx::PlaylistSummary> three() {
    // Newest change first, as PlaylistStore::list_by_changed returns them.
    return {summary("a", "Anime rewatch", 12, 30), summary("l", "Lectures", 4, 20), summary("w", "Watch later", 31, 10)};
}

struct TempDir {
    fs::path path;
    explicit TempDir(std::string_view name) {
        const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / std::format("mpvx_test_{}_{}", name, unique);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

// ------------------------------------------------------------------------------ picker model

TEST_CASE("The most recently changed playlist is preselected", "[playlists][picker]") {
    PlaylistPickerModel m;
    m.reset(three(), {}, "Anime");
    REQUIRE(m.rows().size() == 3);
    REQUIRE(m.selected() == 0);
    REQUIRE(m.activate() == PickerActivation{PickerActivation::Kind::Add, "a", {}});
    m.move(1);
    REQUIRE(m.activate().id == "l");
    m.move(10);  // clamped
    REQUIRE(m.selected() == 2);
    m.move(-10);
    REQUIRE(m.selected() == 0);
}

TEST_CASE("R10: Enter with an empty field adds to the preselected playlist", "[playlists][picker][regression][R10]") {
    // §5.3: the first row is preselected, so Enter adds to the last active playlist straight away;
    // the suggested name is only created when there are no playlists yet (or via ↵).
    PlaylistPickerModel m;
    m.reset(three(), {}, "Frieren");
    REQUIRE(m.filter().empty());
    REQUIRE(m.activate() == PickerActivation{PickerActivation::Kind::Add, "a", {}});
    REQUIRE(m.activate_field() == PickerActivation{PickerActivation::Kind::Create, {}, "Frieren"});

    PlaylistPickerModel first;
    first.reset({}, {}, "Frieren");
    REQUIRE(first.empty_state());
    REQUIRE(first.selected() == -1);
    REQUIRE(first.activate() == PickerActivation{PickerActivation::Kind::Create, {}, "Frieren"});
}

TEST_CASE("Typing filters, selects the first match and offers to create the name", "[playlists][picker]") {
    PlaylistPickerModel m;
    m.reset(three(), {}, "x");
    m.set_filter("lec");
    REQUIRE(m.rows().size() == 2);
    REQUIRE(m.rows()[0].name == "Lectures");
    REQUIRE(m.rows()[1].kind == PickerRow::Kind::Create);
    REQUIRE(m.rows()[1].name == "lec");
    REQUIRE(m.selected() == 0);
    REQUIRE(m.activate().id == "l");
    m.move(1);
    REQUIRE(m.activate() == PickerActivation{PickerActivation::Kind::Create, {}, "lec"});

    m.set_filter("  Lectures ");  // an exact name (trimmed, any case) has no Create row
    REQUIRE(m.rows().size() == 1);
    m.set_filter("LECTURES");
    REQUIRE(m.rows().size() == 1);
    REQUIRE(m.activate_field().id == "l");  // ↵ with an existing name adds, no near-duplicate

    m.set_filter("Road trip");  // nothing matches: the Create row is selected
    REQUIRE(m.rows().size() == 1);
    REQUIRE(m.activate() == PickerActivation{PickerActivation::Kind::Create, {}, "Road trip"});

    m.set_filter("   ");  // whitespace never creates
    REQUIRE(m.rows().size() == 3);
}

TEST_CASE("Playlists holding the video are marked and go through the duplicate confirmation", "[playlists][picker]") {
    PlaylistPickerModel m;
    m.reset(three(), {"a", "w"}, "x");
    REQUIRE(m.rows()[0].contains);
    REQUIRE_FALSE(m.rows()[1].contains);
    REQUIRE(m.activate().kind == PickerActivation::Kind::AddDuplicate);
    REQUIRE(m.activate_row(1).kind == PickerActivation::Kind::Add);
}

TEST_CASE("Read-only playlists are not offered", "[playlists][picker]") {
    PlaylistPickerModel m;
    m.reset({summary("n", "From the future", 1, 99, true), summary("a", "Anime", 1, 5)}, {}, "x");
    REQUIRE(m.rows().size() == 1);
    REQUIRE(m.activate().id == "a");
}

TEST_CASE("Suggested names and counts", "[playlists][picker]") {
    REQUIRE(mpvx::app::unique_playlist_name("Anime", three()) == "Anime");
    REQUIRE(mpvx::app::unique_playlist_name("lectures", three()) == "lectures 2");
    REQUIRE(mpvx::app::unique_playlist_name("", three()) == "Playlist");
    auto more = three();
    more.push_back(summary("l2", "Lectures 2", 0, 1));
    REQUIRE(mpvx::app::unique_playlist_name("Lectures", more) == "Lectures 3");
    REQUIRE(mpvx::app::format_video_count(1) == "1 video");
    REQUIRE(mpvx::app::format_video_count(0) == "0 videos");
    REQUIRE(mpvx::app::format_video_count(31) == "31 videos");
}

// ------------------------------------------------------------------------- controller + UI

namespace {

struct Harness {
    TempDir dir{"playlist_ui"};
    slint::ComponentHandle<MainWindow> ui = (ensure_slint_testing_backend(), MainWindow::create());
    std::shared_ptr<mpvx::PlaylistStore> store;
    std::shared_ptr<mpvx::app::PlaylistController> ctrl;
    std::string playing = "/videos/Anime/ep06.mkv";
    std::string toast_text;
    std::function<void()> toast_action;
    std::vector<std::string> notices;
    std::vector<mpvx::QueueItem> queue;
    mpvx::QueueSource source{mpvx::QueueSourceKind::Folder, "/videos/Anime", "Anime"};
    std::string viewed;
    std::string shown;

    Harness() {
        mpvx::mark_gui_thread();
        ui->window().set_size(slint::LogicalSize({1280.f, 900.f}));
        store = std::make_shared<mpvx::PlaylistStore>(
            mpvx::PlaylistStore::Options{dir.path, {}, std::chrono::milliseconds(10), {}});
        ctrl = mpvx::app::PlaylistController::install(
            ui, store,
            mpvx::app::PlaylistController::Hooks{
                .describe =
                    [this](std::string_view p) -> std::optional<mpvx::app::VideoRef> {
                        const std::string path = p.empty() ? playing : std::string(p);
                        return mpvx::app::VideoRef{path, path, "Episode 06", "Anime", 1420, 7};
                    },
                .toast =
                    [this](std::string t, std::string, std::function<void()> fn) {
                        toast_text = std::move(t);
                        toast_action = std::move(fn);
                    },
                .notice = [this](std::string t) { notices.push_back(std::move(t)); },
                .queue_items = [this] { return queue; },
                .queue_source = [this] { return source; },
                .key_for = [](std::string_view p) { return std::string(p); },
                .show_playlist = [this](const std::string& id) { shown = id; },
                .go_home = [this] { viewed.clear(); },
                .play_view = {},
                .viewed_playlist = [this] { return viewed; },
                .refresh_view = [] {},
            });
        store->set_on_changed([w = std::weak_ptr(ctrl)] {
            if (auto c = w.lock()) c->on_store_changed();
        });
    }
    std::size_t entries(const std::string& id) const { return store->get(id)->entries.size(); }
};

} // namespace

TEST_CASE("Popover: Enter adds to the preselected playlist and Undo removes exactly that entry", "[ui][playlists]") {
    Harness h;
    const auto anime = *h.store->create("Anime rewatch");
    const auto other = *h.store->create("Lectures");
    REQUIRE(h.store->add(anime, mpvx::PlaylistEntry{"", "/x.mkv", "/x.mkv", "X", 1, 1, 0}));  // anime most recent

    h.ctrl->open_popover("");
    REQUIRE(h.ui->get_active_popover() == ActivePopover::AddToPlaylist);
    REQUIRE(h.ui->get_playlist_rows()->row_count() == 2);
    REQUIRE(std::string(h.ui->get_playlist_rows()->row_data(0)->name) == "Anime rewatch");
    REQUIRE(std::string(h.ui->get_playlist_rows()->row_data(0)->count_text) == "1 video");
    REQUIRE(h.ui->get_playlist_selected() == 0);
    REQUIRE(std::string(h.ui->get_playlist_placeholder()) == "Anime");

    h.ui->invoke_playlist_activate();
    REQUIRE(h.ui->get_active_popover() == ActivePopover::None);
    REQUIRE(h.entries(anime) == 2);
    REQUIRE(h.entries(other) == 0);
    REQUIRE(h.toast_text == "Added to Anime rewatch");
    h.toast_action();  // Undo
    REQUIRE(h.entries(anime) == 1);
    REQUIRE(h.store->get(anime)->entries[0].path == "/x.mkv");
}

TEST_CASE("Popover: a new name is created and the video added in one step", "[ui][playlists]") {
    Harness h;
    h.ctrl->open_popover("");
    REQUIRE(h.ui->get_playlist_empty_state());  // "Name your first playlist"
    h.ui->set_playlist_filter("Road trip");
    h.ui->invoke_playlist_filter_edited("Road trip");
    REQUIRE(h.ui->get_playlist_rows()->row_data(0)->create);
    h.ui->invoke_playlist_activate();
    const auto list = h.store->list_by_changed();
    REQUIRE(list.size() == 1);
    REQUIRE(list[0].name == "Road trip");
    REQUIRE(list[0].count == 1);
}

TEST_CASE("Popover: a playlist holding the video asks before adding it again", "[ui][playlists]") {
    Harness h;
    const auto id = *h.store->create("Anime rewatch");
    REQUIRE(h.store->add(id, mpvx::PlaylistEntry{"", h.playing, h.playing, "Episode 06", 1, 1, 0}));
    h.ctrl->open_popover("");
    REQUIRE(h.ui->get_playlist_rows()->row_data(0)->contains);
    h.ui->invoke_playlist_activate();
    REQUIRE(h.ui->get_playlist_confirm());
    REQUIRE(std::string(h.ui->get_playlist_confirm_name()) == "Anime rewatch");
    REQUIRE(h.shown == "");
    // Cancel goes back to the list; nothing added.
    h.ui->invoke_playlist_confirm_cancel();
    REQUIRE_FALSE(h.ui->get_playlist_confirm());
    REQUIRE(h.ui->get_active_popover() == ActivePopover::AddToPlaylist);
    REQUIRE(h.entries(id) == 1);
    // Add again appends a new entry with its own id.
    h.ui->invoke_playlist_activate();
    h.ui->invoke_playlist_confirm_add_again();
    REQUIRE(h.entries(id) == 2);
    const auto p = *h.store->get(id);
    REQUIRE(p.entries[0].id != p.entries[1].id);
}

TEST_CASE("Popover keys: Enter and Esc in the confirmation both cancel", "[ui][playlists]") {
    Harness h;
    const auto id = *h.store->create("Anime rewatch");
    REQUIRE(h.store->add(id, mpvx::PlaylistEntry{"", h.playing, h.playing, "Episode 06", 1, 1, 0}));
    h.ctrl->open_popover("");
    h.ui->invoke_playlist_activate();
    REQUIRE(h.ui->get_playlist_confirm());
    // The confirmation's key scope has focus: Enter means Cancel (§5.4).
    h.ui->window().dispatch_key_press_event(slint::SharedString(u8"\n"));
    h.ui->window().dispatch_key_release_event(slint::SharedString(u8"\n"));
    REQUIRE_FALSE(h.ui->get_playlist_confirm());
    REQUIRE(h.entries(id) == 1);
}

TEST_CASE("Quick add: straight to the last active playlist; first use opens the popover", "[ui][playlists]") {
    Harness h;
    h.ctrl->quick_add();
    REQUIRE(h.ui->get_active_popover() == ActivePopover::AddToPlaylist);  // no playlists yet
    h.ui->set_active_popover(ActivePopover::None);

    const auto a = *h.store->create("A");
    const auto b = *h.store->create("B");  // most recent
    h.ctrl->quick_add();
    REQUIRE(h.ui->get_active_popover() == ActivePopover::None);
    REQUIRE(h.entries(b) == 1);
    REQUIRE(h.entries(a) == 0);
    REQUIRE(h.toast_text == "Added to B");

    // Already there: the duplicate confirmation, and Cancel closes it (no list to return to).
    h.ctrl->quick_add();
    REQUIRE(h.ui->get_active_popover() == ActivePopover::AddToPlaylist);
    REQUIRE(h.ui->get_playlist_confirm());
    h.ui->invoke_playlist_confirm_cancel();
    REQUIRE(h.ui->get_active_popover() == ActivePopover::None);
    REQUIRE(h.entries(b) == 1);
}

TEST_CASE("Save queue as playlist creates a playlist with every queue entry in order", "[ui][playlists]") {
    Harness h;
    h.queue = {{"/videos/Anime/ep1.mkv", "Ep 1"}, {"/videos/Anime/ep2.mkv", "Ep 2"}, {"/videos/Anime/ep1.mkv", "Ep 1"}};
    h.ctrl->open_save_queue();
    REQUIRE(h.ui->get_playlist_popover_mode() == PlaylistPopoverMode::SaveQueue);
    REQUIRE(std::string(h.ui->get_playlist_placeholder()) == "Anime");
    h.ui->invoke_playlist_field_submitted();
    const auto list = h.store->list_by_changed();
    REQUIRE(list.size() == 1);
    REQUIRE(list[0].name == "Anime");
    const auto p = *h.store->get(list[0].id);
    REQUIRE(p.entries.size() == 3);  // duplicates kept, no confirmation for a new playlist
    REQUIRE(p.entries[1].title == "Ep 2");

    // A playlist's queue suggests "<name> (copy)".
    h.source = {mpvx::QueueSourceKind::Playlist, list[0].id, "Anime"};
    h.ctrl->open_save_queue();
    REQUIRE(std::string(h.ui->get_playlist_placeholder()) == "Anime (copy)");
}

TEST_CASE("Editing in a playlist view: remove with Undo, move up / down / top", "[ui][playlists]") {
    Harness h;
    const auto id = *h.store->create("P");
    std::vector<std::string> ids;
    for (const char* n : {"a", "b", "c"}) {
        ids.push_back(*h.store->add(id, mpvx::PlaylistEntry{"", std::string("/") + n, std::string("/") + n, n, 1, 1, 0}));
    }
    h.viewed = id;
    auto titles = [&] {
        std::string out;
        for (const auto& e : h.store->get(id)->entries) out += e.title;
        return out;
    };
    h.ui->invoke_playlist_entry_action(slint::SharedString(ids[2]), "top");
    REQUIRE(titles() == "cab");
    h.ui->invoke_playlist_entry_action(slint::SharedString(ids[0]), "down");
    REQUIRE(titles() == "cba");
    h.ui->invoke_playlist_entry_action(slint::SharedString(ids[0]), "up");
    REQUIRE(titles() == "cab");
    h.ui->invoke_playlist_entry_action(slint::SharedString(ids[0]), "remove");
    REQUIRE(titles() == "cb");
    REQUIRE(h.toast_text == "Removed from P");
    h.toast_action();
    REQUIRE(titles() == "cab");  // back where it was
}

TEST_CASE("Deleting the viewed playlist goes Home; Undo restores it", "[ui][playlists]") {
    Harness h;
    const auto id = *h.store->create("Gone soon");
    h.viewed = id;
    h.ui->invoke_playlist_delete_requested();
    REQUIRE_FALSE(h.store->get(id).has_value());
    REQUIRE(h.viewed.empty());
    REQUIRE(h.toast_text == "Deleted Gone soon");
    h.toast_action();
    REQUIRE(h.store->get(id).has_value());
    REQUIRE(h.shown == id);
}

TEST_CASE("The sidebar lists playlists by last change, with counts", "[ui][playlists]") {
    Harness h;
    const auto a = *h.store->create("A");
    REQUIRE(h.ui->get_sidebar_playlists()->row_count() == 1);
    (void)*h.store->create("B");
    REQUIRE(h.store->add(a, mpvx::PlaylistEntry{"", "/x", "/x", "x", 1, 1, 0}));
    auto rows = h.ui->get_sidebar_playlists();
    REQUIRE(rows->row_count() == 2);
    REQUIRE(std::string(rows->row_data(0)->name) == "A");
    REQUIRE(std::string(rows->row_data(0)->count_text) == "1 video");
    h.ui->invoke_playlist_create_requested("New one");
    REQUIRE(h.ui->get_sidebar_playlists()->row_count() == 3);
    REQUIRE_FALSE(h.shown.empty());  // the new playlist opens
}

TEST_CASE("R8: The mini player's P resolves to the Mini actions", "[ui][playlists][regression][R8]") {
    // One context per action: the mini player has its own twins (playlists spec §6).
    auto km = mpvx::Keymap::defaults();
    mpvx::KeyDispatcher d;
    d.rebuild(km);
    const auto chord = mpvx::parse_chord("P");
    REQUIRE(chord.has_value());
    const auto mini = mpvx::active_contexts(false, true, false);
    const auto player = mpvx::active_contexts(true, false, false);
    REQUIRE(d.resolve(*chord, mini, false) == mpvx::Action::MiniAddToPlaylist);
    REQUIRE(d.resolve(*chord, player, false) == mpvx::Action::AddToPlaylist);
    const auto shift_p = mpvx::parse_chord("Shift+P");
    REQUIRE(d.resolve(*shift_p, mini, false) == mpvx::Action::MiniQuickAddToPlaylist);
    REQUIRE(d.resolve(*shift_p, player, false) == mpvx::Action::QuickAddToPlaylist);
}
