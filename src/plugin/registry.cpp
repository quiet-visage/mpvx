#include "plugin/registry.hpp"

#include "fs_util.hpp"
#include "plugin/item_ids.hpp"
#include "sdk/json.hpp"

#include <fstream>
#include <iterator>
#include <print>
#include <system_error>
#include <utility>

namespace mpvx::plugin {

namespace fs = std::filesystem;

Registry::Registry(fs::path state_dir) : file_(std::move(state_dir) / "plugins.json") {}

PluginsFile Registry::read_locked() const {
    PluginsFile file;
    std::error_code ec;
    if (fs::exists(file_, ec)) {
        std::ifstream in(file_, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        if (sdk::json::read_into<sdk::json::kStrictRead>(file, text)) {
            file = {};
            const fs::path bad = file_.string() + ".bad";
            std::println(stderr, "[mpvx] '{}' can't be read. It was renamed to '{}', and plugins must be approved again.", file_.string(),
                         bad.string());
            fs::rename(file_, bad, ec);
        }
    }
    return file;
}

PluginsFile Registry::load() const {
    const ScopedFileLock lock(file_.string() + ".lock");
    return read_locked();
}

bool Registry::update(const std::function<void(PluginsFile&)>& change) const {
    const ScopedFileLock lock(file_.string() + ".lock");
    const PluginsFile before = read_locked();
    PluginsFile after = before;
    if (after.salt.empty()) after.salt = random_hex_128();
    change(after);
    return after == before || write_private_file_atomic(file_, sdk::json::write(after));
}

SchemeTable saved_schemes(const PluginsFile& file) {
    SchemeTable table = SchemeTable::builtin();
    for (const SchemeRule& rule : file.schemes) (void)table.add(rule);  // a wrong one is left out
    return table;
}

} // namespace mpvx::plugin
