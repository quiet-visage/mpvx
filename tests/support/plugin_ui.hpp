#pragma once

// Settings › Plugins without a real plugin host.

#include "support/slint_testing.hpp"
#include "app-window.h"
#include "app/config_bridge.hpp"
#include "app/plugin_controller.hpp"
#include "app/settings_controller.hpp"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL
#endif
#include <slint-testing.h>

#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::test {

struct FakeHost : plugin::PluginHost {
    std::vector<plugin::PluginView> views;
    std::vector<std::string> system_notes, calls;
    std::function<void()> on_changed;

    void app_ready() override {}
    void media_changed() override {}
    void library_changed() override {}
    void begin_shutdown() override {}
    void shutdown() override {}
    std::vector<plugin::PluginView> plugins() const override { return views; }
    std::vector<std::string> notes() const override { return system_notes; }
    std::vector<std::string> log(std::string_view id) const override { return {std::string(id) + ": started", "hello"}; }
    void set_on_changed(std::function<void()> fn) override { on_changed = std::move(fn); }
    void set_enabled(std::string_view id, bool on) override { calls.push_back(std::string(on ? "on " : "off ") + std::string(id)); }
    void restart(std::string_view id) override { calls.push_back("restart " + std::string(id)); }
    void set_settings(std::string_view id, plugin::PluginSettings values) override { settings[std::string(id)] = std::move(values); }
    void allow_without_isolation(std::string_view id, bool allow) override { calls.push_back(std::string(allow ? "allow " : "isolate ") + std::string(id)); }
    void set_browser(plugin::BrowserSignIn) override {}
    void forget_site(std::string_view id, std::string_view site) override { calls.push_back("forget " + std::string(id) + " " + std::string(site)); }
    void page_opened(std::string_view id) override { calls.push_back("page " + std::string(id)); }
    void run_command(std::string_view id, std::string command, plugin::CommandContext context, Answer answer) override {
        calls.push_back("run " + std::string(id) + " " + command + " " + context.source + " " + context.path);
        answers.push_back(std::move(answer));
        contexts.push_back(std::move(context));
    }

    plugin::Catalog catalog() const override { return store; }
    void refresh_catalog() override { calls.emplace_back("refresh"); }
    void repository_info(std::string_view repo, RepositoryAnswer answer) override {
        calls.push_back("repository " + std::string(repo));
        repository_questions.push_back(std::move(answer));
    }
    void install(std::string_view id, ConsentAnswer answer) override { ask("install " + std::string(id), std::move(answer)); }
    void install_unlisted(std::string_view repo, ConsentAnswer answer) override { ask("install from " + std::string(repo), std::move(answer)); }
    void review(std::string_view id, ConsentAnswer answer) override { ask("review " + std::string(id), std::move(answer)); }
    void approve(std::uint64_t ticket, Answer answer) override {
        calls.push_back("approve " + std::to_string(ticket));
        answers.push_back(std::move(answer));
    }
    void discard(std::uint64_t ticket) override { calls.push_back("discard " + std::to_string(ticket)); }
    void remove(std::string_view id, bool with_data) override { calls.push_back("remove " + std::string(id) + (with_data ? " with data" : "")); }

    std::vector<plugin::Prompt> prompts() const override { return dialogs; }
    void answer_prompt(std::uint64_t ticket, plugin::PromptAnswer answer) override {
        calls.push_back(std::string(answer.accepted ? "accept " : "close ") + std::to_string(ticket));
        prompt_answers.push_back(std::move(answer));
    }
    void browse(std::uint64_t, std::string space, std::string folder, std::string cursor, FoldersAnswer answer) override {
        calls.push_back("browse " + space + "/" + folder + " " + cursor);
        folder_questions.push_back(std::move(answer));
    }
    void create_folder(std::uint64_t, std::string space, std::string parent, std::string name, FolderAnswer answer) override {
        calls.push_back("create " + space + "/" + parent + "/" + name);
        created.push_back(std::move(answer));
    }
    std::vector<plugin::JobView> jobs() const override { return running; }

    plugin::Result<void> register_schemes(mpv_handle*, bool) override { return {}; }
    std::shared_ptr<LibrarySource> make_source(std::string_view) override { return nullptr; }
    plugin::LibraryFolderView library_folder(std::string_view root_uri) const override {
        const auto it = folders.find(std::string(root_uri));
        return it == folders.end() ? plugin::LibraryFolderView{} : it->second;
    }
    void sync_library(bool asked) override { calls.emplace_back(asked ? "sync asked" : "sync"); }
    std::optional<plugin::Error> last_stream_error(std::string_view) const override { return stream_error; }
    void find_subtitles(std::string_view, SubtitlesAnswer answer) override { answer({}); }
    void open_link(std::string_view url, LinkAnswer answer) override {
        calls.push_back("link " + std::string(url));
        links.push_back(std::move(answer));
    }

    std::vector<plugin::Prompt> dialogs;
    std::vector<plugin::PromptAnswer> prompt_answers;
    std::vector<FoldersAnswer> folder_questions;
    std::vector<FolderAnswer> created;
    std::vector<plugin::JobView> running;
    std::map<std::string, plugin::LibraryFolderView> folders;
    std::optional<plugin::Error> stream_error;
    std::vector<LinkAnswer> links;
    plugin::Catalog store;
    std::vector<RepositoryAnswer> repository_questions;
    std::map<std::string, plugin::PluginSettings> settings;
    std::vector<Answer> answers;           // of commands and approvals, not called yet
    std::vector<plugin::CommandContext> contexts;  // of commands
    std::vector<ConsentAnswer> questions;  // of installations, not called yet

private:
    void ask(std::string call, ConsentAnswer answer) {
        calls.push_back(std::move(call));
        questions.push_back(std::move(answer));
    }
};

inline plugin::PluginView view(std::string id, plugin::PluginState state, bool enabled = true) {
    plugin::PluginView v;
    v.id = id;
    v.name = "Plugin " + id;
    v.version = "1.0.0";
    v.state = state;
    v.enabled = enabled;
    return v;
}

struct PluginsHarness {
    slint::ComponentHandle<MainWindow> ui = (ensure_slint_testing_backend(), MainWindow::create());
    std::shared_ptr<ConfigStore> store = std::make_shared<ConfigStore>(parse_config(""), "/nonexistent-mpvx-test/config.toml");
    std::shared_ptr<LibraryService> library = std::make_shared<LibraryService>();
    std::shared_ptr<app::ConfigPersistence> persistence = std::make_shared<app::ConfigPersistence>(store, library);
    std::shared_ptr<FakeHost> host = std::make_shared<FakeHost>();
    std::shared_ptr<app::PluginController> ctrl;
    std::shared_ptr<app::SettingsController> settings;
    DialogResult picked;  // the file picker's answer
    bool asked_for_folder{false};
    std::vector<DialogRequest> file_dialogs;  // that a plugin asked for, with their answers
    std::vector<std::function<void(DialogResult)>> file_answers;
    std::string current;  // what is playing
    std::vector<std::string> opened, notices;

    explicit PluginsHarness(std::vector<plugin::PluginView> views) {
        ui->window().set_size(slint::LogicalSize({1280.f, 2800.f}));
        host->views = std::move(views);
        app::PluginController::Hooks hooks;
        hooks.pick = [this](bool folder, const std::function<void(DialogResult)>& done) {
            asked_for_folder = folder;
            done(picked);
        };
        hooks.pick_file = [this](DialogRequest request, std::function<void(DialogResult)> done) {
            file_dialogs.push_back(std::move(request));
            file_answers.push_back(std::move(done));
        };
        hooks.open_settings = [this] { settings->open(SettingsPage::Plugins); };
        hooks.open_url = [this](const std::string& url) { opened.push_back(url); };
        hooks.notice = [this](const std::string& text) { notices.push_back(text); };
        hooks.current_path = [this] { return current; };
        hooks.commands_changed = [this](std::vector<app::CommandKey> commands) {
            if (settings) settings->keybinds().set_commands(std::move(commands));
        };
        ctrl = app::PluginController::install(ui, host, store, std::move(hooks));
        app::SettingsRuntime rt;
        rt.plugins_summary = [this] { return ctrl->summary(); };
        rt.plugins_opened = [this] { ctrl->page_opened(); };
        rt.config_replaced = [this] { ctrl->apply_config(); };
        settings = app::SettingsController::install(ui, store, persistence, std::move(rt));
        store->on_keymap_changed = [this] { settings->on_keymap_changed(); };
        settings->open(SettingsPage::Plugins);
        host->calls.clear();
    }
    // Runs what was posted to the event loop.
    void pump() {
        slint::invoke_from_event_loop([] { slint::quit_event_loop(); });
        slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
    }
    auto find(std::string_view label) { return slint::testing::ElementHandle::find_by_accessible_label(ui, label); }
    bool shows(std::string_view label) { return !find(label).empty(); }
    void press(std::string_view label, slint::language::AccessibleRole role = slint::language::AccessibleRole::Button) {
        for (const auto& e : find(label)) {
            if (e.accessible_role() == role) return e.invoke_accessible_default_action();
        }
        FAIL("no such control: " << label);
    }
    // The last one: of a dialog, not of the page below it.
    void press_last(std::string_view label) {
        std::optional<slint::testing::ElementHandle> last;
        for (const auto& e : find(label)) {
            if (e.accessible_role() == slint::language::AccessibleRole::Button) last = e;
        }
        if (!last) FAIL("no such control: " << label);
        last->invoke_accessible_default_action();
    }
};

} // namespace mpvx::test
