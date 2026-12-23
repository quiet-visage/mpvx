// mpvx --plugin-check <folder> (docs/plugin-system-spec.md §16).
#include "plugin/host.hpp"

#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <mutex>
#include <print>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace mpvx::plugin {

namespace fs = std::filesystem;

int check_plugin(const fs::path& folder, HostOptions options) {
    const auto fine = [](std::string_view what) { std::println(stderr, "ok       {}", what); };
    const auto wrong = [](std::string_view what) { std::println(stderr, "problem  {}", what); };

    std::error_code ec;
    const fs::path where = fs::canonical(folder, ec);
    Manifest manifest;
    const auto errors = check_package(ec ? folder : where, manifest);
    for (const ManifestError& e : errors) wrong(std::format("{}{}{}: {}", kManifestName, e.field.empty() ? "" : ": ", e.field, e.message));
    if (!errors.empty()) return 1;
    fine(std::format("{} describes {} {}", kManifestName, manifest.name, manifest.version));

    // A profile of its own: the check must not depend on, or change, the user's.
    std::string pattern = (fs::temp_directory_path(ec) / "mpvx-plugin-check-XXXXXX").string();
    if (ec || !::mkdtemp(pattern.data())) {
        wrong("no temporary folder can be created");
        return 1;
    }
    const fs::path profile = pattern;
    options.state_dir = profile / "state";
    options.cache_dir = profile / "cache";
    options.data_dir = profile / "data";
    options.runtime_dir = profile / "run";
    options.bundled_dir.clear();
    options.dev = DevPlugin{where, !options.dev || options.dev->isolated};

    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::string> problems;
    bool ready = false;
    {
        Host host(std::move(options), {});
        const auto state = [&] {
            const auto views = host.plugins();
            return views.empty() ? PluginState::Stopped : views.front().state;
        };
        host.set_on_changed([&] {
            std::lock_guard lock(mutex);
            changed.notify_all();
        });
        host.app_ready();
        host.restart(manifest.id);  // whatever would activate it
        {
            std::unique_lock lock(mutex);
            // The host has its own deadlines, so this only guards against a mistake in it.
            changed.wait_for(lock, std::chrono::seconds(30), [&] {
                const PluginState s = state();
                ready = s == PluginState::Ready;
                return ready || s == PluginState::Blocked || s == PluginState::Backoff || s == PluginState::Failed;
            });
        }
        if (ready) {
            fine("answers \"initialize\"");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));  // it may fail right after that
        }
        host.shutdown();
        host.set_on_changed({});
        problems = host.problems(manifest.id);
        if (!problems.empty()) {
            for (const std::string& line : host.log(manifest.id)) std::println(stderr, "log      {}", line);
        }
    }
    fs::remove_all(profile, ec);
    for (const std::string& p : problems) wrong(p);
    if (!ready && problems.empty()) wrong("didn't start");
    if (ready && problems.empty()) fine("stops when asked to");
    return ready && problems.empty() ? 0 : 1;
}

} // namespace mpvx::plugin
