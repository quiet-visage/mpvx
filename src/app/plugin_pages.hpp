#pragma once

// The pages that plugins fill themselves, and the jobs popover (docs/plugin-system-spec.md §10.4,
// §10.5). GUI thread only.

#include "app-window.h"
#include "mpvx/plugin.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mpvx::app {

class PluginPages {
public:
    using Run = std::function<void(const std::string& id, const std::string& command, plugin::CommandContext)>;
    explicit PluginPages(Run run);
    void wire(const PluginUi& g);  // calls back until this is destroyed

    void show_rail(const PluginUi& g, const std::vector<plugin::PluginView>& views, const std::string& open);
    void show_page(const PluginUi& g, const plugin::PluginView* view);  // nullptr: no page is open
    void show_jobs(const PluginUi& g, std::vector<plugin::JobView> jobs);

private:
    void press_page(int row, int button) const;
    void press_job(int job, int button) const;

    const Run run_;
    const std::shared_ptr<slint::VectorModel<PluginRailItem>> rail_;
    const std::shared_ptr<slint::VectorModel<PluginPageRow>> page_;
    const std::shared_ptr<slint::VectorModel<PluginJob>> job_rows_;
    std::string page_id_;
    std::vector<std::vector<plugin::ErrorAction>> page_actions_;  // by row
    std::vector<plugin::JobView> jobs_;
    const std::shared_ptr<PluginPages*> self_;  // for the callbacks
};

// One line about how far it is: "Upload · 412 of 1200 MB · 43 s left".
[[nodiscard]] std::string job_status(const plugin::JobView& job);
// 0 to 1 over all its phases.
[[nodiscard]] double job_progress(const plugin::JobView& job);

} // namespace mpvx::app
