#include "plugin/registry.hpp"

#include "fs_util.hpp"
#include "plugin/item_ids.hpp"
#include "sdk/files.hpp"
#include "sdk/json.hpp"

#include <print>
#include <system_error>
#include <utility>

namespace mpvx::plugin {

namespace fs = std::filesystem;

Registry::Registry(fs::path state_dir) : file_(std::move(state_dir) / "plugins.json") {}

std::optional<PluginsFile> Registry::read_locked() const {
    std::optional<PluginsFile> file(std::in_place);
    std::error_code ec;
    if (fs::status(file_, ec).type() == fs::file_type::not_found) return file;
    const auto text = sdk::read_file(file_);
    if (!text) {  // that says nothing about what is in it
        std::println(stderr, "[mpvx] '{}' can't be opened. Plugins must be approved again until it can.", file_.string());
        file.reset();
    } else if (sdk::json::read_into<sdk::json::kStrictRead>(*file, *text)) {
        file.emplace();
        const fs::path bad = file_.string() + ".bad";
        std::println(stderr, "[mpvx] '{}' can't be read. It was renamed to '{}', and plugins must be approved again.", file_.string(), bad.string());
        fs::rename(file_, bad, ec);
    }
    return file;
}

PluginsFile Registry::load() const {
    const ScopedFileLock lock(file_.string() + ".lock");
    return read_locked().value_or(PluginsFile{});
}

bool Registry::update(const std::function<void(PluginsFile&)>& change) const {
    const ScopedFileLock lock(file_.string() + ".lock");
    const auto before = read_locked();
    if (!before) return false;
    PluginsFile after = *before;
    if (after.salt.empty()) after.salt = random_hex_128();
    change(after);
    return after == *before || write_private_file_atomic(file_, sdk::json::write(after));
}

SchemeTable saved_schemes(const PluginsFile& file) {
    SchemeTable table = SchemeTable::builtin();
    for (const SchemeRule& rule : file.schemes) (void)table.add(rule);  // a wrong one is left out
    return table;
}

} // namespace mpvx::plugin
