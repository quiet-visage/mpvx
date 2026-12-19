#pragma once

// Small file-system helpers shared by mpvx_core (private header).

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace mpvx {

// Atomic, durable replace (docs/configuration-ui-spec.md §7.4, watch-history-resume-spec §5.4):
// writes a PID-unique sibling temp file with O_EXCL, fsyncs it, renames it over the target,
// then fsyncs the directory, so a crash or concurrent writer can never leave a truncated file.
// If `target` is a symlink (dotfile managers), the link's target is replaced and the link itself
// is preserved. Keeps the existing file's permission bits.
// `durable = false` skips both fsyncs: the replace is still atomic and survives a *process*
// crash (the page cache does), but not a power loss.
// Creates missing parent directories. A failure is logged to stderr with its cause.
[[nodiscard]] bool write_file_atomic(const std::filesystem::path& target, std::string_view data,
                                     bool durable = true);

// The same, always durable, for secrets: the file is readable by its owner only, whatever mode it
// had before, and a symlink at `target` is replaced instead of followed.
[[nodiscard]] bool write_private_file_atomic(const std::filesystem::path& target, std::string_view data);

// RAII advisory flock(2) on a sibling lock file (watch-history-resume-spec §5.4).
// Uses LOCK_EX | LOCK_NB with bounded backoff so broken remote filesystems never hang shutdown.
class ScopedFileLock {
public:
    explicit ScopedFileLock(const std::filesystem::path& lock_path,
                            std::chrono::milliseconds timeout = std::chrono::milliseconds(250));
    ~ScopedFileLock();

    ScopedFileLock(const ScopedFileLock&) = delete;
    ScopedFileLock& operator=(const ScopedFileLock&) = delete;
    ScopedFileLock(ScopedFileLock&& other) noexcept;
    ScopedFileLock& operator=(ScopedFileLock&& other) noexcept;

    [[nodiscard]] bool locked() const noexcept { return fd_ >= 0; }
    void unlock() noexcept;

private:
    int fd_{-1};
};

// Canonicalizes a local filesystem path via weakly_canonical(), falling back to
// absolute().lexically_normal() on error. Never throws; rejects embedded NUL bytes.
[[nodiscard]] std::string canonicalize_local_path(std::string_view path) noexcept;

// TSV field escaping shared by watch-history.tsv and playlist files
// (docs/playlists-queue-spec.md §5.2): `\`, tab, LF and CR become `\\`, `\t`, `\n`, `\r`.
// Unescaping passes unknown escapes and a trailing backslash through literally.
[[nodiscard]] std::string escape_tsv_field(std::string_view sv);
[[nodiscard]] std::string unescape_tsv_field(std::string_view sv);

// 128 random bits as 32 lowercase hex digits, from getrandom(2) (playlist and entry ids,
// docs/playlists-queue-spec.md §7.2). Falls back to std::random_device if getrandom fails.
[[nodiscard]] std::string random_hex_id();

// True for exactly 32 lowercase hex digits (the shape random_hex_id() produces).
[[nodiscard]] bool is_hex_id(std::string_view s) noexcept;

} // namespace mpvx
