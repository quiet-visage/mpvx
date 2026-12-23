#pragma once

// LibrarySource for gdrive:// roots (docs/google-drive-spec.md §6.2, §6.5–6.7). Enumeration
// walks the in-memory index only: no network calls on the scanner thread. Folder strings are
// gdrive://<acct>/folder/<id>; the root itself is named by its root URI.

#include "cloud/drive_api.hpp"
#include "cloud/drive_index.hpp"
#include "mpvx/cloud_uri.hpp"
#include "mpvx/library_source.hpp"

#include <atomic>
#include <functional>
#include <memory>

namespace mpvx::cloud {

// What a DriveSource needs from the service for its account.
struct AccountContext {
    std::string account;
    // Null until the account's tokens load (check_account / sign-in on the service's io thread),
    // while library, stream and transfer threads already read it: always go through api().
    [[nodiscard]] std::shared_ptr<DriveApi> api() const { return api_.load(std::memory_order_acquire); }
    void set_api(std::shared_ptr<DriveApi> a) { api_.store(std::move(a), std::memory_order_release); }
    std::shared_ptr<DriveIndex> index;
    std::function<std::optional<Account>()> info;  // current account snapshot
    std::function<bool()> frame_grabs_allowed;      // config + metered network (§6.6 tier 2)
    std::function<std::string(std::string_view drive_id)> shared_drive_name;

private:
    std::atomic<std::shared_ptr<DriveApi>> api_;
};

class DriveSource final : public LibrarySource {
public:
    DriveSource(std::shared_ptr<AccountContext> ctx, CloudUri root);

    [[nodiscard]] const std::string& root_uri() const noexcept override { return root_str_; }
    [[nodiscard]] std::string display_name() const override;
    [[nodiscard]] SourceIcon icon() const noexcept override { return SourceIcon::Cloud; }
    [[nodiscard]] SourceAvailability availability() const override;
    [[nodiscard]] bool contains(std::string_view folder) const override;
    [[nodiscard]] std::string parent_folder(std::string_view folder) const override;
    [[nodiscard]] std::vector<Crumb> crumbs(std::string_view folder) const override;
    void list(std::string_view folder, EntryVisitor visit) override;
    void walk(std::string_view folder, std::size_t budget, EntryVisitor visit) override;
    void fill_details(SourceEntry& e) override;
    [[nodiscard]] std::string folder_of(const SourceEntry& e) const override;
    [[nodiscard]] std::string playback_uri(const SourceEntry& e) const override;
    [[nodiscard]] std::string history_key(const SourceEntry& e) const override;
    [[nodiscard]] std::unique_ptr<RangeReader> open_range(std::string_view playback_uri) override;
    [[nodiscard]] bool serves(std::string_view playback_uri) const override;
    [[nodiscard]] std::optional<std::string> parent_of_file(std::string_view playback_uri) const override;
    bool visit_file(std::string_view playback_uri, EntryVisitor visit) override;
    bool visit_history_key(std::string_view key, EntryVisitor visit) override;
    [[nodiscard]] std::optional<std::string> thumbnail_bytes(
        std::string_view playback_uri, uint32_t max_dim = 320) override;
    [[nodiscard]] std::optional<std::string> sidecar_cover_bytes(std::string_view playback_uri) override;
    [[nodiscard]] bool allow_frame_grab() const override;
    [[nodiscard]] bool remote_ready() const override;
    [[nodiscard]] std::string badge_path() const override;
    [[nodiscard]] std::string tooltip() const override;

private:
    // Folder string → folder id ("" for the shared-with-me root).
    [[nodiscard]] std::optional<std::string> folder_id(std::string_view folder) const;
    [[nodiscard]] std::string root_folder_id() const;
    void visit_children(const std::string& id, const std::function<bool(const IndexNode&)>& fn) const;

    std::shared_ptr<AccountContext> ctx_;
    CloudUri root_;
    std::string root_str_;
};

} // namespace mpvx::cloud
