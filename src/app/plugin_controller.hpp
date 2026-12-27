#pragma once

// Settings › Plugins and what plugins report (docs/plugin-system-spec.md §12.1). GUI thread only.

#include "app-window.h"
#include "app/keybinds_controller.hpp"
#include "app/plugin_dialogs.hpp"
#include "app/plugin_pages.hpp"
#include "mpvx/config.hpp"
#include "mpvx/file_dialog.hpp"
#include "mpvx/plugin.hpp"

#include <slint.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::app {

class PluginController : public std::enable_shared_from_this<PluginController> {
public:
    struct Hooks {
        std::function<void(bool folder, std::function<void(DialogResult)>)> pick;  // a folder or a program
        PluginDialogs::PickFile pick_file;                                         // that a plugin asks for
        std::function<void(const std::string& url)> open_url;
        std::function<void(const std::string& text)> notice;
        std::function<std::string()> current_path;  // of the open video, or its address; "" = none
        std::function<void(std::vector<CommandKey>)> commands_changed;
        std::function<void()> open_settings;  // on the Plugins page
    };
    static std::shared_ptr<PluginController> install(const slint::ComponentHandle<MainWindow>& ui,
                                                     std::shared_ptr<plugin::PluginHost> host,
                                                     std::shared_ptr<ConfigStore> store, Hooks hooks = {});
    // The host doesn't call back any more.
    void detach();

    void apply_config();  // the config was replaced: Undo or Reload
    [[nodiscard]] std::string summary() const;
    void refresh();
    void page_opened();  // Settings › Plugins
    void set_enabled(std::string_view id, bool on);
    void show(const std::string& id);  // opens its page in Settings
    void install_plugin(const std::string& id);
    void run_command(const std::string& id, const std::string& command, plugin::CommandContext context);
    void run_shortcut(const CommandKey& command);
    // Gives an opened address to the plugin that takes such links. False: none does.
    bool open_link(const std::string& url);

private:
    PluginController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<plugin::PluginHost> host,
                     std::shared_ptr<ConfigStore> store, Hooks hooks);
    void wire(const MainWindow& ui);
    void show_log(std::string id);
    void refresh_details(const MainWindow& ui, const std::vector<plugin::PluginView>& views);
    void refresh_store(const MainWindow& ui, const std::vector<plugin::PluginView>& views);
    void open_store();
    void close_store();
    void select_plugin(int index);  // in the store
    void load_repository();
    void show_repository(RepositoryCard card);
    void refresh_commands(const std::vector<plugin::PluginView>& views);
    // `busy`: what is shown as busy until the answer comes. An ID, or "" for the repository field.
    [[nodiscard]] plugin::PluginHost::ConsentAnswer answer_for(std::string busy);
    void open_page(std::string id);  // "" = the list
    void begin(std::string busy);
    void ask(plugin::Consent consent);
    void show_consent();  // the first one that isn't answered yet
    void answer_consent(bool yes);
    void forget_settings(const std::string& id);
    void fail_with(std::string text);
    void change_setting(int row, std::optional<ConfigStore::PluginValue> value);
    void setting_action(int row);
    [[nodiscard]] const plugin::SettingView* setting(int row) const;

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<plugin::PluginHost> host_;
    std::shared_ptr<ConfigStore> store_;
    std::shared_ptr<slint::VectorModel<PluginRow>> rows_;
    std::shared_ptr<slint::VectorModel<slint::SharedString>> notes_;
    std::shared_ptr<slint::VectorModel<PluginPermission>> permissions_;
    std::shared_ptr<slint::VectorModel<SettingRow>> settings_;
    std::shared_ptr<slint::VectorModel<slint::SharedString>> sites_;
    std::shared_ptr<slint::VectorModel<AvailablePlugin>> available_;
    std::shared_ptr<slint::VectorModel<PluginMenuItem>> player_menu_;
    std::shared_ptr<slint::VectorModel<PluginMenuItem>> item_menu_;
    Hooks hooks_;
    std::shared_ptr<PluginDialogs> dialogs_;
    PluginPages pages_;
    std::string log_id_;
    std::string page_id_;  // whose page is open; "" = the list
    std::optional<plugin::PluginView> page_;
    std::string store_id_;  // selected in the store; "" = none
    std::string store_repo_;
    slint::Timer repository_timer_;
    std::uint64_t repository_asked_{0};  // so that an answer about another plugin isn't shown
    std::string error_;
    std::set<std::string> busy_;
    std::deque<plugin::Consent> consents_;  // the dialog shows the first
    std::atomic<bool> refresh_posted_{false};
};

// The words of §12.1.
[[nodiscard]] std::string plugin_status(const plugin::PluginView& view);

} // namespace mpvx::app
