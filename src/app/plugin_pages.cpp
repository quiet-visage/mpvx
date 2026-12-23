#include "app/plugin_pages.hpp"

#include "app/plugin_rows.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <ranges>
#include <utility>

namespace mpvx::app {

using plugin::JobView;
using plugin::PluginView;

namespace {

constexpr std::size_t kMaxRail = 6;  // the others are in the list of plugins

[[nodiscard]] double fraction(const plugin::JobPhase& p) { return p.total > 0 ? std::clamp(p.done / p.total, 0.0, 1.0) : 0.0; }

[[nodiscard]] std::string amount(double v) { return std::format("{:.{}f}", v, v < 10 && std::abs(v - std::round(v)) > 0.05 ? 1 : 0); }

[[nodiscard]] std::string time_left(double seconds) {
    const auto s = static_cast<long long>(std::clamp(seconds, 0.0, 1e6));
    if (s < 60) return std::format("{} s left", s);
    if (s < 3600) return std::format("{} min left", (s + 59) / 60);
    return std::format("{} h {} min left", s / 3600, s % 3600 / 60);
}

} // namespace

double job_progress(const JobView& job) {
    if (job.phases.empty()) return 0;
    double sum = 0;
    for (const plugin::JobPhase& p : job.phases) sum += fraction(p);
    return sum / static_cast<double>(job.phases.size());
}

std::string job_status(const JobView& job) {
    std::string out;
    const auto add = [&](std::string_view text) {
        if (!text.empty()) out += (out.empty() ? "" : " · ") + std::string(text);
    };
    switch (job.state) {
        case JobView::State::Queued: return job.message.empty() ? "Waiting" : job.message;
        case JobView::State::Failed: return job.message.empty() ? "Failed" : job.message;
        case JobView::State::Done: return job.message.empty() ? "Done" : job.message;
        case JobView::State::Paused: add("Paused"); break;
        case JobView::State::Running: break;
    }
    // The first phase that isn't finished, or the last one.
    const auto open = std::ranges::find_if(job.phases, [](const plugin::JobPhase& p) { return p.total <= 0 || p.done < p.total; });
    if (!job.phases.empty()) {
        const plugin::JobPhase& p = open == job.phases.end() ? job.phases.back() : *open;
        add(p.label);
        const std::string unit = job.unit.empty() ? "" : " " + job.unit;
        if (p.total > 0) {
            add(std::format("{} of {}{}", amount(p.done), amount(p.total), unit));
        } else if (p.done > 0) {
            add(amount(p.done) + unit);
        }
    }
    if (job.eta_s && job.state == JobView::State::Running) add(time_left(*job.eta_s));
    add(job.message);
    return out.empty() ? "Running" : out;
}

PluginPages::PluginPages(Run run)
    : run_(std::move(run))
    , rail_(std::make_shared<slint::VectorModel<PluginRailItem>>())
    , page_(std::make_shared<slint::VectorModel<PluginPageRow>>())
    , job_rows_(std::make_shared<slint::VectorModel<PluginJob>>())
    , self_(std::make_shared<PluginPages*>(this)) {}

void PluginPages::wire(const PluginUi& g) {
    g.set_rail(rail_);
    g.set_page(page_);
    g.set_jobs(job_rows_);
    const std::weak_ptr<PluginPages*> weak = self_;
    g.on_page_button([weak](int row, int button) {
        if (const auto s = weak.lock()) (*s)->press_page(row, button);
    });
    g.on_job_button([weak](int job, int button) {
        if (const auto s = weak.lock()) (*s)->press_job(job, button);
    });
}

void PluginPages::show_rail(const PluginUi& g, const std::vector<PluginView>& views, const std::string& open) {
    std::vector<PluginRailItem> rows;
    int active = -1;
    for (const PluginView& v : views) {
        if (!v.enabled || !v.own_page || rows.size() == kMaxRail) continue;
        if (v.id == open) active = static_cast<int>(rows.size());
        rows.push_back({shared(v.id), shared(v.name)});
    }
    update_rows(*rail_, std::move(rows));
    g.set_rail_active(active);
}

void PluginPages::show_page(const PluginUi& g, const PluginView* view) {
    std::vector<PluginPageRow> rows;
    page_id_ = view ? view->id : std::string();
    page_actions_.clear();
    if (view) {
        for (const plugin::PageSection& section : view->page) {
            int step = 0;
            for (const plugin::PageRow& r : section.rows) {
                PluginPageRow row{};
                row.first = &r == &section.rows.front();
                row.section = shared(section.title);
                row.step = section.steps ? ++step : 0;
                row.icon = shared(r.icon);
                row.title = shared(r.title);
                row.detail = shared(r.detail);
                row.state = shared(r.state);
                row.progress = r.progress ? static_cast<float>(*r.progress) : -1.0F;
                const std::size_t i = rows.size();
                row.buttons = keep_rows<PluginButton>(i < page_->row_count() ? page_->row_data(i)->buttons : nullptr, button_rows(r.actions));
                rows.push_back(std::move(row));
                page_actions_.push_back(r.actions);
            }
        }
    }
    update_rows(*page_, std::move(rows));
    g.set_page_note(view && view->secrets_in_file
                        ? shared(std::format("This system has no keyring, so {} keeps its passwords in a file that only you can read.", view->name))
                        : slint::SharedString());
}

void PluginPages::show_jobs(const PluginUi& g, std::vector<JobView> jobs) {
    jobs_ = std::move(jobs);
    std::vector<PluginJob> rows;
    int active = 0;
    double progress = 0;
    for (const JobView& j : jobs_) {
        const std::size_t i = rows.size();
        const std::optional<PluginJob> old = i < job_rows_->row_count() ? job_rows_->row_data(i) : std::nullopt;
        if (j.state == JobView::State::Queued || j.state == JobView::State::Running) {
            ++active;
            progress += job_progress(j);
        }
        PluginJob row{};
        row.title = shared(j.title);
        row.detail = shared(j.detail.empty() ? j.plugin_name : std::format("{} · {}", j.plugin_name, j.detail));
        row.status = shared(job_status(j));
        row.failed = j.state == JobView::State::Failed;
        std::vector<PluginJobPhase> phases;
        for (const plugin::JobPhase& p : j.phases) phases.push_back({shared(p.label), static_cast<float>(fraction(p))});
        row.phases = keep_rows<PluginJobPhase>(old ? old->phases : nullptr, std::move(phases));
        row.buttons = keep_rows<PluginButton>(old ? old->buttons : nullptr, button_rows(j.actions));
        rows.push_back(std::move(row));
    }
    update_rows(*job_rows_, std::move(rows));
    g.set_jobs_active(active);
    g.set_jobs_progress(active > 0 ? static_cast<float>(progress / active) : 1.0F);
    if (jobs_.empty() && g.get_jobs_open()) g.set_jobs_open(false);
}

void PluginPages::press_page(int row, int button) const {
    if (row < 0 || static_cast<std::size_t>(row) >= page_actions_.size()) return;
    const auto& actions = page_actions_[static_cast<std::size_t>(row)];
    if (button < 0 || static_cast<std::size_t>(button) >= actions.size()) return;
    const plugin::ErrorAction a = actions[static_cast<std::size_t>(button)];
    run_(std::string(page_id_), a.command, {.source = "page", .args = a.args});
}

void PluginPages::press_job(int job, int button) const {
    if (job < 0 || static_cast<std::size_t>(job) >= jobs_.size()) return;
    const JobView j = jobs_[static_cast<std::size_t>(job)];
    if (button < 0 || static_cast<std::size_t>(button) >= j.actions.size()) return;
    const plugin::ErrorAction& a = j.actions[static_cast<std::size_t>(button)];
    run_(j.plugin, a.command, {.source = "job", .job = j.id, .args = a.args});
}

} // namespace mpvx::app
