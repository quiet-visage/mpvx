#pragma once

// The dialogs that plugins ask for, one at a time, and the browser for their folders
// (docs/plugin-system-spec.md §10.4). GUI thread only.

#include "app-window.h"
#include "mpvx/file_dialog.hpp"
#include "mpvx/plugin.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::app {

class PluginDialogs : public std::enable_shared_from_this<PluginDialogs> {
public:
    using PickFile = std::function<void(DialogRequest, std::function<void(DialogResult)> on_gui)>;
    static std::shared_ptr<PluginDialogs> install(const slint::ComponentHandle<MainWindow>& ui, std::shared_ptr<plugin::PluginHost> host, PickFile pick);
    void refresh();  // the host's dialogs may have changed

private:
    PluginDialogs(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<plugin::PluginHost> host, PickFile pick);
    void wire(const PluginUi& g);
    void open(const PluginUi& g);
    void show(const PluginUi& g, bool visible);
    void submit();
    void cancel();

    // The form
    void show_fields();
    void set_value(int field, const std::function<std::optional<plugin::PluginSettingValue>(const plugin::PluginSetting&)>& value, bool redraw);
    void check(int field, int option, bool on);  // option -1: all of them
    [[nodiscard]] const plugin::FormField* field(int index) const;

    void pick();

    // The folders
    void load_places(std::string cursor);
    void open_place(int index);
    void load_folders(std::string cursor);  // of the last one in trail_
    void open_folder(int index);
    void cut_trail(std::size_t length);
    void create_folder(const std::string& name);
    void show_folders();
    template <typename T>
    [[nodiscard]] std::function<void(plugin::Result<T>)> when_answered(std::function<void(PluginDialogs&, plugin::Result<T>)> fn);

    slint::ComponentWeakHandle<MainWindow> ui_;
    const std::shared_ptr<plugin::PluginHost> host_;
    const PickFile pick_;
    std::optional<plugin::Prompt> prompt_;  // the one that is shown
    std::string told_;                      // its problem as the host has it
    bool picking_{false};                   // the system's file dialog is open

    std::shared_ptr<slint::VectorModel<PluginField>> fields_;
    std::vector<std::shared_ptr<slint::VectorModel<PluginCheck>>> checks_;  // by field; nullptr = not a checklist
    plugin::PluginSettings values_;

    std::shared_ptr<slint::VectorModel<PluginFolder>> place_rows_, folder_rows_;
    std::shared_ptr<slint::VectorModel<slint::SharedString>> trail_rows_;
    std::vector<plugin::RemoteFolder> places_, folders_, trail_;
    int place_{-1};
    std::string cursor_, folder_problem_;
    bool can_create_{false}, loading_{false};
    std::uint64_t question_{0};  // answers to older ones are dropped
};

} // namespace mpvx::app
