#pragma once

// Settings › Plugins and what plugins report (docs/plugin-system-spec.md §12.1). GUI thread only.

#include "app-window.h"
#include "mpvx/config.hpp"
#include "mpvx/plugin.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace mpvx::app {

class PluginController : public std::enable_shared_from_this<PluginController> {
public:
    static std::shared_ptr<PluginController> install(const slint::ComponentHandle<MainWindow>& ui,
                                                     std::shared_ptr<plugin::PluginHost> host,
                                                     std::shared_ptr<ConfigStore> store);
    // The host doesn't call back any more.
    void detach();

    void apply_config();  // the config was replaced: Undo or Reload
    [[nodiscard]] std::string summary() const;
    void refresh();

private:
    PluginController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<plugin::PluginHost> host,
                     std::shared_ptr<ConfigStore> store);
    void wire(MainWindow& ui);
    void set_enabled(std::string_view id, bool on);
    void show_log(std::string id);

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<plugin::PluginHost> host_;
    std::shared_ptr<ConfigStore> store_;
    std::shared_ptr<slint::VectorModel<PluginRow>> rows_;
    std::shared_ptr<slint::VectorModel<slint::SharedString>> notes_;
    std::string log_id_;
    std::atomic<bool> refresh_posted_{false};
};

// The words of §12.1.
[[nodiscard]] std::string plugin_status(const plugin::PluginView& view);

} // namespace mpvx::app
