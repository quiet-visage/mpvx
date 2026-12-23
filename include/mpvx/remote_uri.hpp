#pragma once

// Addresses of remote videos and folders, such as gdrive://<space>/file/<id>
// (docs/plugin-system-spec.md §3.4). Each scheme is described by a rule from a plugin's manifest,
// so mpvx can read its history, playlists and library folders before any plugin runs, and after
// one was removed. Pure string work with no dependencies: always built.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx {

inline constexpr std::size_t kMaxRemoteIdLength = 256;
inline constexpr std::size_t kMaxSchemeRoots = 8;

// Templates are made of whole path segments: "{space}", "{id}" or literal text.
struct SchemeRule {
    std::string scheme;              // "gdrive"
    std::string file;                // "gdrive://{space}/file/{id}"
    std::string folder;              // "gdrive://{space}/folder/{id}"
    std::vector<std::string> roots;  // library-root forms other than `folder`
    std::string history_key;         // "gdrive:{id}"; must start with "<scheme>:"
    std::string owner;               // plugin id
    friend bool operator==(const SchemeRule&, const SchemeRule&) = default;
};

enum class RemoteUriKind : uint8_t { File, Folder, Root };

struct RemoteUri {
    RemoteUriKind kind{RemoteUriKind::Root};
    std::string scheme;
    std::string space;
    std::string id;  // empty for a root form without {id}
    friend bool operator==(const RemoteUri&, const RemoteUri&) = default;
};

enum class SchemeError : uint8_t { BadScheme, Reserved, Taken, BadTemplate, BadHistoryKey };

class SchemeTable {
public:
    [[nodiscard]] static SchemeTable builtin();  // holds the gdrive rule, owner "gdrive"

    // A rule with the scheme and the owner of an existing one replaces it (a plugin update).
    // On an error the table is unchanged.
    std::expected<void, SchemeError> add(SchemeRule rule);

    // "<scheme>://…" of a rule here. The rest of the address may still be wrong.
    [[nodiscard]] bool known_scheme(std::string_view uri) const noexcept;
    // "<scheme>:…" of a rule here: an address, or a history key.
    [[nodiscard]] bool known_prefix(std::string_view key) const noexcept;
    [[nodiscard]] std::optional<RemoteUri> parse(std::string_view uri) const;
    [[nodiscard]] bool is_library_root(std::string_view uri) const;                    // Folder or Root
    [[nodiscard]] std::optional<std::string> history_key(std::string_view uri) const;  // File only
    // The file that a history key names. `space` is empty if the rule's keys don't have it.
    [[nodiscard]] std::optional<RemoteUri> parse_history_key(std::string_view key) const;
    // The address of a file or folder; "" for an unknown scheme.
    [[nodiscard]] std::string file_uri(std::string_view scheme, std::string_view space, std::string_view id) const;
    [[nodiscard]] std::string folder_uri(std::string_view scheme, std::string_view space, std::string_view id) const;
    // The plugin that an address or a history key belongs to; "" for an unknown scheme.
    [[nodiscard]] std::string_view owner(std::string_view uri_or_key) const noexcept;
    [[nodiscard]] std::span<const SchemeRule> rules() const noexcept { return rules_; }

private:
    std::vector<SchemeRule> rules_;
};

// [A-Za-z0-9._~-]{1,256}, and neither "." nor "..".
[[nodiscard]] bool is_remote_id(std::string_view s) noexcept;

// Names no plugin can claim: http, https, file, content, and everything mpv handles itself.
[[nodiscard]] bool is_reserved_scheme(std::string_view scheme) noexcept;

// "<scheme>://<id>/<id>…" with a scheme no rule describes and that isn't reserved. Its plugin is
// unknown (plugins.json was lost, or config.toml was copied from another computer), so mpvx keeps
// the address and shows it as unavailable (§12.3).
[[nodiscard]] bool is_unclaimed_remote_uri(std::string_view uri) noexcept;
// The same for a history key, "<scheme>:<IDs and colons>".
[[nodiscard]] bool is_unclaimed_history_key(std::string_view key) noexcept;

// The rules in use. Starts as SchemeTable::builtin(); app startup installs the ones saved in
// plugins.json before it reads the config or the history. Any thread. A table stays valid after a
// newer one is installed.
[[nodiscard]] const SchemeTable& scheme_table() noexcept;
void install_scheme_table(SchemeTable table);

// "<scheme>://…" of a scheme in use: a remote video or folder, served by a LibrarySource.
[[nodiscard]] inline bool is_remote_uri(std::string_view s) noexcept { return scheme_table().known_scheme(s); }

} // namespace mpvx
