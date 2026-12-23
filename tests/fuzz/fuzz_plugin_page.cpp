// Fuzz target: the pages of a plugin's library (docs/plugin-system-spec.md §9, §28.1). The input is
// read twice: as the JSON of `library.page`, and as a list of small pages over few names, so that
// loops, shortcuts and moved folders are common.
#include "fuzz_support.hpp"
#include "plugin/remote_index.hpp"
#include "plugin/wire/codec.hpp"
#include "plugin/wire/source.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace mpvx::plugin;

namespace {

constexpr std::string_view kNames = "abcdefgt";

struct Reader {
    const uint8_t* data;
    std::size_t left;
    [[nodiscard]] unsigned next() {
        if (left == 0) return 0;
        --left;
        return *data++;
    }
};

std::string name(unsigned n) { return std::string(1, kNames[n % kNames.size()]); }

Page read_page(Reader& in) {
    Page p;
    p.space = "s";
    const unsigned flags = in.next();
    p.reset = (flags & 1u) != 0;
    p.done = (flags & 2u) != 0;
    if ((flags & 4u) != 0) p.cursor = name(in.next());
    for (unsigned n = (flags >> 3u) & 3u; n > 0; --n) p.remove.push_back(name(in.next()));
    for (unsigned n = (flags >> 5u) & 7u; n > 0; --n) {
        const unsigned what = in.next();
        Node node;
        node.id = name(what);
        node.name = node.id;
        node.kind = static_cast<NodeKind>((what >> 3u) & 3u);
        for (unsigned k = (what >> 5u) & 3u; k > 0; --k) node.parents.push_back(name(in.next()));
        if ((what & 0x80u) != 0) node.target = name(in.next());
        p.upsert.push_back(std::move(node));
    }
    return p;
}

// Everything that can be seen of the tree. Building it ends, whatever the tree looks like.
std::string look(const RemoteIndex& index) {
    std::string out = index.complete("s") ? "complete" : "";
    for (const char c : kNames) {
        const std::string id(1, c);
        out += "\n" + id;
        const auto n = index.node("s", id);
        if (!n) continue;
        out += "=" + std::to_string(static_cast<int>(n->kind)) + n->target + "<";
        std::vector<std::string> parents = n->parents, children;
        std::ranges::sort(parents);
        for (const std::string& p : parents) out += p;
        std::size_t seen = 0;
        index.children("s", id, [&](const Node& child) {
            children.push_back(child.id + child.name);
            return ++seen <= kNames.size();
        });
        FUZZ_ASSERT(seen <= kNames.size());
        std::ranges::sort(children);
        out += ">";
        for (const std::string& child : children) out += child + ",";
        if (const auto path = index.path_to("s", id, "t")) {
            FUZZ_ASSERT(path->size() <= kNames.size());
            out += "^" + std::to_string(path->size());
        }
    }
    return out;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    (void)wire::decode<wire::PageParams>(std::string(reinterpret_cast<const char*>(data), size));

    // Some 60 pages: a longer list shows nothing new and takes long.
    Reader in{data, std::min<std::size_t>(size, 256)};
    RemoteIndex index("/dev/null/no-files", 6);  // saving fails, and two of the names are too many
    while (in.left > 0) {
        if ((in.next() & 3u) == 0) {
            const std::string before = look(index);
            index.abandon_sync("s");
            FUZZ_ASSERT(look(index) == before);
        }
        (void)index.begin_sync("s");
        const Page p = read_page(in);
        const std::string before = look(index);
        const bool ok = index.apply(p).has_value();
        const std::string after = look(index);
        FUZZ_ASSERT(ok || after == before);
        FUZZ_ASSERT(index.size() <= 12);  // of the tree, and of the one that replaces it
        (void)index.apply(p);
        FUZZ_ASSERT(look(index) == after);
    }
    return 0;
}
