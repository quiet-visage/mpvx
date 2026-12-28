#include "plugin/legacy_drive.hpp"

#include "sdk/files.hpp"
#include "sdk/json.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <format>
#include <optional>
#include <system_error>

namespace mpvx::plugin {

namespace fs = std::filesystem;

namespace legacy_json {
// The parts of transfers.json that matter here.
struct Transfer {
    std::string id, state, staging_dir;
};
struct Transfers {
    std::vector<Transfer> transfers;
};
} // namespace legacy_json

namespace {

constexpr std::string_view kDrive = "gdrive";
constexpr std::string_view kAccounts = "cloud-accounts.json";
constexpr std::string_view kTransfers = "transfers.json";
constexpr std::uintmax_t kSmall = 1u << 20;

// Held by a window of an mpvx that still has its own Google Drive.
class TransfersLock {
public:
    explicit TransfersLock(const fs::path& state) : fd_(::open((state / "transfers.json.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600)) {
        held_ = fd_ >= 0 && ::flock(fd_, LOCK_EX | LOCK_NB) == 0;
    }
    ~TransfersLock() {
        if (fd_ >= 0) ::close(fd_);
    }
    TransfersLock(const TransfersLock&) = delete;
    TransfersLock& operator=(const TransfersLock&) = delete;
    [[nodiscard]] bool held() const noexcept { return held_; }

private:
    int fd_;
    bool held_{false};
};

[[nodiscard]] bool is_transfer_id(std::string_view id) { return !id.empty() && id.size() <= 64 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos; }

// Links the videos, which can be many gigabytes. On another disk that isn't possible: then nothing is kept, and
// the transfer begins again.
void link_folder(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(from, ec)) || fs::exists(to, ec)) return;
    // Under another name until it is complete.
    const fs::path part = to.string() + ".part";
    fs::remove_all(part, ec);
    fs::create_directories(part, ec);
    for (auto it = fs::directory_iterator(from, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->is_symlink(ec)) continue;
        const fs::path target = part / it->path().filename();
        // Small ones are notes that yt-dlp adds to.
        if (it->file_size(ec) < kSmall) {
            fs::copy_file(it->path(), target, ec);
        } else {
            fs::create_hard_link(it->path(), target, ec);
        }
        if (ec) break;
    }
    if (!ec) fs::rename(part, to, ec);
    if (ec) fs::remove_all(part, ec);
}

[[nodiscard]] std::string replaced(std::string text, std::string_view from, std::string_view to) {
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
    return text;
}

} // namespace

bool succeeds_drive(PluginOrigin origin, std::string_view id) noexcept { return id == kDrive && origin != PluginOrigin::Unlisted; }

bool has_legacy_drive(const fs::path& state) {
    std::error_code ec;
    return fs::exists(state / kAccounts, ec);
}

std::expected<LegacyTransfers, std::string> copy_legacy_drive(const LegacyDrive& d) {
    const auto failed = [&](const fs::path& file) { return std::unexpected(std::format("Your Google Drive accounts can't be copied to the plugin: a problem with {}.", file.string())); };
    LegacyTransfers out;
    std::error_code ec;
    if (!has_legacy_drive(d.state)) return out;
    const TransfersLock lock(d.state);
    if (!lock.held()) return std::unexpected("Close the other mpvx window, then start mpvx again. It still uses your Google Drive accounts.");
    const sdk::FolderLock accounts_lock(d.state);
    fs::create_directories(d.plugin_state, ec);

    if (const fs::path from = d.state / kTransfers, to = d.plugin_state / kTransfers; fs::exists(from, ec)) {
        const auto text = sdk::read_file(from);
        if (!text) return failed(from);
        const bool has_some = fs::exists(to, ec);  // the plugin's own, or from an earlier attempt
        legacy_json::Transfers file;
        // A damaged file has nothing to go on with. mpvx's own Google Drive ignored it as well.
        if (!sdk::json::read_into<sdk::json::kStrictRead>(file, *text)) {
            const fs::path staging = d.cache / "staging";
            for (const legacy_json::Transfer& t : file.transfers) {
                const bool over = t.state == "done" || t.state == "cancelled";
                out.unfinished = out.unfinished || !(over || t.state == "failed" || t.state == "paused");
                if (has_some || over || !is_transfer_id(t.id) || (!t.staging_dir.empty() && fs::path(t.staging_dir) != staging)) continue;
                link_folder(staging / t.id, d.plugin_cache / "staging" / t.id);
            }
            // "" is the plugin's own folder. One that the user chose keeps its path in the sandbox.
            const std::string mine = std::format("\"staging_dir\":{}", sdk::json::write(staging.string()));
            if (!has_some && !sdk::write_private_file(to, replaced(*text, mine, R"("staging_dir":"")"))) return failed(to);
        }
    }

    // Last: with the accounts, the plugin has all it needs.
    const fs::path from = d.state / kAccounts;
    const fs::path to = d.plugin_state / kAccounts;
    if (fs::exists(to, ec)) return out;
    const auto text = sdk::read_file(from);
    if (!text) return failed(from);
    if (!sdk::write_private_file(to, *text)) return failed(to);
    return out;
}

std::vector<Secrets::Adopted> legacy_drive_secrets() { return {{"gdrive-client-secret", "client."}, {"gdrive-refresh", "refresh."}}; }

fs::path legacy_drive_secrets_file(const fs::path& state) { return state / "cloud-secrets.json"; }

} // namespace mpvx::plugin
