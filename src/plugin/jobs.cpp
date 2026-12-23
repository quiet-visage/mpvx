#include "plugin/jobs.hpp"

#include <algorithm>
#include <utility>

namespace mpvx::plugin {

bool Jobs::update(JobView job) {
    std::lock_guard lock(mutex_);
    std::vector<JobView>& list = jobs_[job.plugin];
    if (const auto it = std::ranges::find(list, job.id, &JobView::id); it != list.end()) {
        *it = std::move(job);
        return true;
    }
    if (list.size() >= kMaxJobs) return false;
    list.push_back(std::move(job));
    return true;
}

bool Jobs::remove(std::string_view plugin, std::string_view id) {
    std::lock_guard lock(mutex_);
    const auto it = jobs_.find(plugin);
    return it != jobs_.end() && std::erase_if(it->second, [&](const JobView& j) { return j.id == id; }) > 0;
}

bool Jobs::forget(std::string_view plugin) {
    std::lock_guard lock(mutex_);
    const auto it = jobs_.find(plugin);
    if (it == jobs_.end()) return false;
    const bool had = !it->second.empty();
    jobs_.erase(it);
    return had;
}

std::vector<JobView> Jobs::list() const {
    std::lock_guard lock(mutex_);
    std::vector<JobView> out;
    for (const auto& [plugin, list] : jobs_) out.append_range(list);
    return out;
}

} // namespace mpvx::plugin
