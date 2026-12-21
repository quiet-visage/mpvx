// Headless Slint UI tests for Google Drive (docs/google-drive-spec.md §12.3).
#include "support/slint_testing.hpp"
#include "app-window.h"
#include "app/cloud_controller.hpp"
#include "app/config_bridge.hpp"
#include "app/settings_controller.hpp"
#include "mpvx/library.hpp"
#include "support/cloud_test_util.hpp"
#include "support/fake_google.hpp"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL
#endif
#include <slint-testing.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using namespace mpvx;

namespace {

struct UiHarness {
    test::TempDir tmp{"ui"};
    test::FakeGoogle g;
    slint::ComponentHandle<MainWindow> ui = (ensure_slint_testing_backend(), MainWindow::create());
    std::shared_ptr<ConfigStore> store;
    std::shared_ptr<LibraryService> library = std::make_shared<LibraryService>();
    std::shared_ptr<app::ConfigPersistence> persistence;
    std::shared_ptr<cloud::CloudService> cloud;
    std::shared_ptr<app::CloudController> ctrl;
    std::shared_ptr<app::SettingsController> settings;
    std::vector<std::string> opened;
    std::string json_path;

    UiHarness() {
        ui->window().set_size(slint::LogicalSize({1280.f, 2800.f}));
        store = std::make_shared<ConfigStore>(parse_config(""), "/nonexistent-mpvx-test/config.toml");
        persistence = std::make_shared<app::ConfigPersistence>(store, library);
        cloud::CloudOptions o;
        o.state_dir = tmp.path / "state";
        o.cache_dir = tmp.path / "cache";
        o.endpoints = g.endpoints();
        o.force_file_secrets = true;
        o.open_browser = test::fake_browser(g);
        o.backoff_scale = 0.0;
        cloud = cloud::CloudService::create(o);
        json_path = std::string(MPVX_TEST_DATA_DIR) + "/cloud/client_secret_installed.json";
        app::CloudControllerDeps deps;
        deps.open_url = [this](const std::string& u) { opened.push_back(u); };
        deps.pick_json_file = [this](std::function<void(DialogResult)> done) { done({DialogStatus::Selected, json_path}); };
        deps.default_library_root = [] { return std::filesystem::path("/home/test/Videos"); };
        ctrl = app::CloudController::install(ui, cloud, store, deps);
        app::SettingsRuntime rt;
        rt.default_library_root = [] { return std::filesystem::path("/home/test/Videos"); };
        rt.pick_drive_folder = [this](std::function<void(std::string)> done) { ctrl->pick_drive_folder(std::move(done)); };
        rt.drive_folder_available = [] { return true; };
        rt.describe_drive_root = [this](std::string_view uri) { return ctrl->describe_root(uri); };
        settings = app::SettingsController::install(ui, store, persistence, std::move(rt));
    }
    ~UiHarness() { cloud->shutdown(); }

    // Runs queued event-loop work (service callbacks re-posted to the GUI thread).
    void pump() {
        slint::invoke_from_event_loop([] { slint::quit_event_loop(); });
        slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
    }
    bool pump_until(const std::function<bool()>& pred, std::chrono::seconds timeout = std::chrono::seconds(10)) {
        const auto end = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < end) {
            pump();
            ctrl->refresh_models();
            if (pred()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    }
    CloudUi& g_ui() { return const_cast<CloudUi&>(ui->global<CloudUi>()); }
    std::size_t buttons(std::string_view label) {
        std::size_t n = 0;
        for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
            if (e.accessible_role() == slint::language::AccessibleRole::Button) ++n;
        }
        return n;
    }
    bool has_label(std::string_view label) { return !slint::testing::ElementHandle::find_by_accessible_label(ui, label).empty(); }
    std::string sign_in() {
        g_ui().invoke_import_client();
        REQUIRE(pump_until([&] { return g_ui().get_clients()->row_count() == 1; }));
        g_ui().invoke_add_account();
        REQUIRE(pump_until([&] {
            auto a = g_ui().get_accounts();
            return a->row_count() == 1 && a->row_data(0)->state_kind == 0;
        }));
        const std::string id(g_ui().get_accounts()->row_data(0)->id);
        // First connection: the account's mpvx folder becomes its Drive library folder.
        REQUIRE(pump_until([&] { return cloud->account(id)->library_setup_done; }));
        return id;
    }
};

} // namespace

TEST_CASE("Settings › Cloud: setup card when no client exists", "[ui][cloud]") {
    UiHarness h;
    h.settings->open(SettingsPage::Cloud);
    h.pump();
    REQUIRE(h.ui->get_settings_category() == SettingsCategory::Cloud);
    REQUIRE(h.buttons("Import client_secret.json…") == 1);
    REQUIRE(h.buttons("Open") == 5);
    REQUIRE_FALSE(h.has_label("Add account…"));
    for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(h.ui, "Open")) {
        e.invoke_accessible_default_action();
        break;
    }
    REQUIRE(h.opened == std::vector<std::string>{"https://console.cloud.google.com/projectcreate"});
    // The generic [cloud] rows follow, grouped under headings.
    auto rows = h.ui->get_settings_rows();
    REQUIRE(rows->row_count() == 10);
    REQUIRE(rows->row_data(1)->group == "Saving");
    REQUIRE(rows->row_data(2)->group == "");
    REQUIRE(rows->row_data(1)->kind == ::SettingKind::Text);
    REQUIRE(rows->row_data(1)->placeholder == "bv*+ba/b");
}

TEST_CASE("Settings › Cloud: import validation messages", "[ui][cloud]") {
    UiHarness h;
    h.settings->open(SettingsPage::Cloud);
    h.json_path = std::string(MPVX_TEST_DATA_DIR) + "/cloud/client_secret_web.json";
    h.g_ui().invoke_import_client();
    REQUIRE(h.pump_until([&] { return !h.g_ui().get_message().empty(); }));
    REQUIRE(h.g_ui().get_message() == "This is a Web application client. Create a Desktop app client instead.");
    REQUIRE(h.g_ui().get_message_error());
    h.json_path = std::string(MPVX_TEST_DATA_DIR) + "/cloud/token.json";
    h.g_ui().invoke_import_client();
    REQUIRE(h.pump_until([&] { return h.g_ui().get_message() == "This isn't a client_secret.json file from Google Cloud."; }));
    h.g_ui().invoke_add_client_manual("not-a-client", "x");
    REQUIRE(h.pump_until([&] { return h.g_ui().get_message() == "The client ID must end with .apps.googleusercontent.com."; }));
}

TEST_CASE("Settings › Cloud: accounts, state chips and remove confirmation", "[ui][cloud]") {
    UiHarness h;
    h.settings->open(SettingsPage::Cloud);
    const std::string id = h.sign_in();
    h.pump();
    REQUIRE(h.has_label("me@example.com"));
    REQUIRE(h.buttons("Add account…") == 1);
    REQUIRE(h.g_ui().get_accounts()->row_data(0)->state_label == "Connected");
    REQUIRE(h.g_ui().get_default_target() == "mpvx · me@example.com");
    REQUIRE(h.g_ui().get_can_save());

    h.g_ui().invoke_account_action(slint::SharedString(id), "remove");
    h.pump();
    REQUIRE(std::string(h.g_ui().get_confirm_remove_text()).starts_with("Remove me@example.com? Its library folders"));
    REQUIRE(h.has_label(std::string(h.g_ui().get_confirm_remove_text())));
    h.g_ui().invoke_account_action(slint::SharedString(id), "remove-cancel");
    REQUIRE(h.g_ui().get_confirm_remove_text().empty());

    // Its Drive roots leave the library too.
    const auto fid = *find_config_field("library", "roots");
    (void)h.store->set(fid, std::vector<std::string>{"/srv/videos", std::format("gdrive://{}/root", id)});
    h.g_ui().invoke_account_action(slint::SharedString(id), "remove-confirmed");
    REQUIRE(h.pump_until([&] { return h.g_ui().get_accounts()->row_count() == 0; }));
    REQUIRE(h.store->config().library.roots == std::vector<std::string>{"/srv/videos"});
}

TEST_CASE("RootList shows Drive roots with the cloud glyph", "[ui][cloud][roots]") {
    UiHarness h;
    const std::string id = h.sign_in();
    const auto fid = *find_config_field("library", "roots");
    (void)h.store->set(fid, std::vector<std::string>{std::format("gdrive://{}/root", id)});
    h.settings->open(SettingsPage::Library);
    h.pump();
    std::optional<SettingRow> row;
    auto rows = h.ui->get_settings_rows();
    for (std::size_t i = 0; i < rows->row_count(); ++i) {
        if (rows->row_data(i)->id == fid) row = rows->row_data(i);
    }
    REQUIRE(row);
    REQUIRE(row->items->row_data(0)->cloud);
    REQUIRE(row->items->row_data(0)->name == "My Drive");
    REQUIRE(row->items->row_data(0)->detail == "me@example.com");
    REQUIRE(row->secondary_text == "Add Google Drive folder…");
    REQUIRE(h.buttons("Add Google Drive folder…") == 1);
}

TEST_CASE("Drive folder browser: navigation, crumbs, confirm", "[ui][cloud][browser]") {
    UiHarness h;
    const std::string id = h.sign_in();
    h.g.add_file({.id = "FA", .name = "Anime", .mime = "application/vnd.google-apps.folder", .parents = {"0ARootFolder"}});
    h.g.add_file({.id = "FB", .name = "Movies", .mime = "application/vnd.google-apps.folder", .parents = {"0ARootFolder"}});
    h.g.add_file({.id = "FC", .name = "Season 1", .mime = "application/vnd.google-apps.folder", .parents = {"FA"}});
    std::optional<std::string> picked;
    h.ctrl->pick_drive_folder([&](std::string uri) { picked = std::move(uri); });
    auto& g = h.g_ui();
    REQUIRE(g.get_browser_open());
    REQUIRE_FALSE(g.get_browser_save_mode());
    REQUIRE(h.pump_until([&] { return g.get_browser_folders()->row_count() == 3; }));  // + mpvx
    REQUIRE(g.get_browser_places()->row_data(0)->name == "My Drive");
    REQUIRE(g.get_browser_places()->row_data(1)->name == "Shared with me");
    REQUIRE(h.has_label("Anime"));
    g.invoke_browser_open_folder(0);  // Anime
    REQUIRE(h.pump_until([&] { return g.get_browser_folders()->row_count() == 1; }));
    REQUIRE(g.get_browser_crumbs()->row_count() == 2);
    REQUIRE(g.get_browser_current_name() == "Anime");
    g.invoke_browser_up();
    REQUIRE(h.pump_until([&] { return g.get_browser_folders()->row_count() == 3; }));
    g.invoke_browser_open_folder(1);  // Movies
    h.pump();
    g.invoke_browser_confirm();
    REQUIRE_FALSE(g.get_browser_open());
    REQUIRE(picked == std::format("gdrive://{}/folder/FB", id));

    // Save mode: user folders need full access; mpvx-created folders are writable (§7.8).
    std::optional<std::string> target;
    h.g_ui().invoke_change_default_target();
    REQUIRE(g.get_browser_save_mode());
    REQUIRE(h.pump_until([&] { return g.get_browser_folders()->row_count() == 3; }));
    REQUIRE_FALSE(g.get_browser_folders()->row_data(0)->writable);
    REQUIRE(g.get_browser_folders()->row_data(2)->name == "mpvx");
    REQUIRE(g.get_browser_folders()->row_data(2)->writable);  // created by mpvx
    REQUIRE_FALSE(g.get_browser_current_writable());
    g.invoke_browser_new_folder("Saved");
    REQUIRE(h.pump_until([&] { return g.get_browser_current_name() == "Saved"; }));
    REQUIRE(g.get_browser_current_writable());
    g.invoke_browser_confirm();
    REQUIRE(h.pump_until([&] { return std::string(g.get_default_target()).starts_with("Saved · "); }));
}

TEST_CASE("Transfers popover: row actions per state, pill hidden when empty", "[ui][cloud][transfers]") {
    UiHarness h;
    auto& g = h.g_ui();
    h.pump();
    REQUIRE_FALSE(h.has_label("Transfers"));
    auto row = [](const char* id, const char* title, const char* state, bool active, const char* diag) {
        TransferRow r{};
        r.id = id;
        r.title = title;
        r.target = "mpvx · me";
        r.state = state;
        r.status_line = state;
        r.staged = true;
        r.upload_frac = 0.5f;
        r.active = active;
        r.diagnostic = diag;
        return r;
    };
    std::vector<TransferRow> rows{row("t1", "Active video", "uploading", true, ""), row("t2", "Broken video", "failed", false, "ERROR: x"),
                                  row("t3", "Saved video", "done", false, "")};
    g.set_transfers(std::make_shared<slint::VectorModel<TransferRow>>(rows));
    g.set_transfers_active(1);
    g.set_transfers_open(true);
    h.pump();
    REQUIRE(h.has_label("1 transfers running"));
    REQUIRE(h.buttons("Pause") == 1);
    REQUIRE(h.buttons("Retry") == 1);
    REQUIRE(h.buttons("Details") == 1);
    REQUIRE(h.buttons("Play") == 1);
    REQUIRE(h.buttons("Open in Drive") == 1);
    REQUIRE(h.buttons("Remove") == 2);
    g.set_transfers_read_only(true);
    h.pump();
    REQUIRE(h.buttons("Pause") == 0);
    REQUIRE(h.has_label("Active video"));
}

TEST_CASE("Reconnect banner over the library", "[ui][cloud]") {
    UiHarness h;
    auto& g = h.g_ui();
    h.ui->set_view_mode(AppViewMode::Picker);
    g.set_reconnect_email("me@example.com");
    g.set_reconnect_account("0123");
    h.pump();
    REQUIRE(h.has_label("me@example.com needs to sign in again"));
    REQUIRE(h.buttons("Reconnect") == 1);
}

TEST_CASE("Connecting an account adds its mpvx folder to the library once", "[ui][cloud][roots]") {
    UiHarness h;
    const std::string id = h.sign_in();
    const auto acct = h.cloud->account(id);
    REQUIRE_FALSE(acct->mpvx_folder_id.empty());
    const std::string mpvx_root = std::format("gdrive://{}/folder/{}", id, acct->mpvx_folder_id);
    // The implicit XDG Videos default is written in, so local videos stay.
    REQUIRE(h.store->config().library.roots == std::vector<std::string>{"/home/test/Videos", mpvx_root});
    REQUIRE(h.g.file(acct->mpvx_folder_id)->name == "mpvx");
    REQUIRE(h.cloud->default_target()->account == id);  // saves land in the same folder

    // Settings › Cloud › Library shows it, and Change… replaces it in place.
    h.settings->open(SettingsPage::Cloud);
    h.pump();
    auto& g = h.g_ui();
    REQUIRE(g.get_library_folders()->row_count() == 1);
    REQUIRE(g.get_library_folders()->row_data(0)->name == "mpvx");
    REQUIRE(h.has_label("Videos in this Drive folder appear in your library. Add more folders in Settings › Library."));
    h.g.add_file({.id = "FM", .name = "Movies", .mime = "application/vnd.google-apps.folder", .parents = {"0ARootFolder"}});
    g.invoke_change_library_folder(slint::SharedString(id));
    REQUIRE(g.get_browser_open());
    REQUIRE(h.pump_until([&] { return g.get_browser_folders()->row_count() == 2; }));
    g.invoke_browser_open_folder(0);  // Movies (FM sorts before fold…)
    h.pump();
    g.invoke_browser_confirm();
    const std::string movies = std::format("gdrive://{}/folder/FM", id);
    REQUIRE(h.store->config().library.roots == std::vector<std::string>{"/home/test/Videos", movies});

    // Removed by the user: never added back.
    const auto fid = *find_config_field("library", "roots");
    (void)h.store->set(fid, std::vector<std::string>{"/home/test/Videos"});
    h.ctrl->refresh_models();
    h.pump();
    REQUIRE(h.store->config().library.roots == std::vector<std::string>{"/home/test/Videos"});
    REQUIRE(h.pump_until([&] { return h.g_ui().get_library_folders()->row_data(0)->name == ""; }));
}

TEST_CASE("Drive folder browser: shared drives belong to the selected account", "[ui][cloud][browser][regression]") {
    UiHarness h;
    const std::string first = h.sign_in();
    h.g.set_user("9876543210", "other@example.com");
    h.g_ui().invoke_add_account();
    REQUIRE(h.pump_until([&] {
        auto a = h.g_ui().get_accounts();
        return a->row_count() == 2 && a->row_data(1)->state_kind == 0;
    }));
    auto& g = h.g_ui();
    h.ctrl->pick_drive_folder([](std::string) {});
    REQUIRE(h.pump_until([&] { return !g.get_browser_loading() && g.get_browser_places()->row_count() == 2; }));
    h.pump_until([] { return false; }, std::chrono::seconds(1));  // the shared-drive reply is in
    h.g.add_drive("D1", "Team");
    g.invoke_browser_select_account(1 - g.get_browser_account_index());
    REQUIRE(h.pump_until([&] { return g.get_browser_places()->row_count() == 3; }, std::chrono::seconds(3)));
    REQUIRE(g.get_browser_places()->row_data(2)->name == "Team (Shared drive)");
}

TEST_CASE("Drive folder browser: reopening ignores replies meant for the closed one", "[ui][cloud][browser][regression]") {
    UiHarness h;
    h.sign_in();
    h.g.add_drive("D1", "Team");
    auto& g = h.g_ui();
    h.ctrl->pick_drive_folder([](std::string) {});
    h.ctrl->pick_drive_folder([](std::string) {});  // reopened before any reply arrived
    REQUIRE(h.pump_until([&] { return g.get_browser_places()->row_count() >= 3; }));
    h.pump_until([] { return false; }, std::chrono::seconds(1));
    REQUIRE(g.get_browser_places()->row_count() == 3);
}

TEST_CASE("Save to Google Drive: the card fits its content and grows for a playlist", "[ui][cloud]") {
    UiHarness h;
    h.ui->window().set_size(slint::LogicalSize({1280.f, 800.f}));
    h.g_ui().set_save_target("mpvx · me@example.com");
    h.g_ui().set_save_open(true);
    h.pump();
    auto card_height = [&] {
        for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(h.ui, "Save to Google Drive")) {
            if (e.accessible_role() == slint::language::AccessibleRole::Groupbox) return e.size().height;
        }
        FAIL("no Save to Google Drive card");
        return 0.f;
    };
    REQUIRE(h.buttons("Save") == 1);
    REQUIRE(h.buttons("Cancel") == 1);
    // Title, URL field, target row and buttons: no fixed-height gap under the target row.
    const float single = card_height();
    CHECK(single > 120.f);
    CHECK(single < 220.f);

    // A status line makes the card taller instead of squeezing the rows.
    h.g_ui().set_save_status("Checking the link…");
    h.pump();
    CHECK(card_height() > single);

    auto rows = std::make_shared<slint::VectorModel<PlaylistEntryRow>>();
    for (int i = 0; i < 12; ++i) rows->push_back({slint::SharedString("Video " + std::to_string(i)), true});
    h.g_ui().set_save_playlist(rows);
    h.g_ui().set_save_playlist_title("Playlist");
    h.pump();
    CHECK(card_height() == Catch::Approx(520.f));
}
