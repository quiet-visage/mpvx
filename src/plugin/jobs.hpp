#pragma once

// The jobs that plugins show (docs/plugin-system-spec.md §10.5). They are the plugins' own: mpvx
// forgets them when the plugin stops. Any thread.

#include "mpvx/plugin.hpp"

#include <cstddef>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

class Jobs {
public:
    static constexpr std::size_t kMaxJobs = 200;  // of one plugin

    // A new job is added at the end. False if there are too many.
    [[nodiscard]] bool update(JobView job);
    // Whether there was something to forget
    bool remove(std::string_view plugin, std::string_view id);
    bool forget(std::string_view plugin);
    [[nodiscard]] std::vector<JobView> list() const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::vector<JobView>, std::less<>> jobs_;  // by plugin
};

} // namespace mpvx::plugin
