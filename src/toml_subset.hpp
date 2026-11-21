#pragma once

// TOML subset parser (docs/configuration-ui-spec.md §7.2, §7.2.1). Private header.
//
// Knows TOML syntax and nothing about mpvx. The schema binder (src/config.cpp) receives one
// callback per `key = value` statement and never sees syntax.

#include "mpvx/config_problem.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace mpvx::toml_subset {

struct Pos {
    uint32_t line{1};
    uint32_t column{1};
};

struct StrRef {
    uint32_t offset{0};
    uint32_t size{0};
};
struct StrList {
    uint32_t first{0};
    uint32_t count{0};
};

using Value = std::variant<bool, int64_t, double, StrRef, StrList>;

struct Scratch {
    std::string text;          // decoded string bytes (escapes resolved)
    std::vector<StrRef> list;  // array elements

    void clear() noexcept {
        text.clear();
        list.clear();
    }
    [[nodiscard]] std::string_view str(StrRef r) const noexcept { return {text.data() + r.offset, r.size}; }
    [[nodiscard]] std::string_view item(StrList l, uint32_t i) const noexcept { return str(list[l.first + i]); }
};

struct Limits {
    uint32_t max_input_bytes = 256 * 1024;
    uint32_t max_key_bytes = 64;
    uint32_t max_string_bytes = 4 * 1024;
    uint32_t max_array_items = 64;
    uint32_t max_problems = 100;  // then one "too many problems" entry, and stop
};

struct Entry {
    std::string_view section;  // view into the input ("" for root keys)
    std::string_view key;      // view into the input
    std::string_view raw;      // source text of the value, verbatim (for passthrough)
    const Value& value;
    Pos pos;                   // position of the key
};

struct Stats {
    uint64_t steps{0};  // cursor steps; the fuzzers assert steps <= 4 * size + 64
};

using SinkFn = void (*)(void* ctx, const Entry&);

void parse_raw(std::string_view input, Scratch& scratch, SinkFn sink, void* ctx,
               std::vector<ConfigProblem>& problems, const Limits& limits, Stats* stats);

// Sink: void(const Entry&). Every Pos in `problems` lies inside the input or at EOF.
template <typename Sink>
void parse(std::string_view input, Scratch& scratch, Sink&& sink, std::vector<ConfigProblem>& problems,
           const Limits& limits = {}, Stats* stats = nullptr) {
    auto thunk = [](void* ctx, const Entry& e) { (*static_cast<std::remove_reference_t<Sink>*>(ctx))(e); };
    parse_raw(input, scratch, thunk, static_cast<void*>(&sink), problems, limits, stats);
}

// Validates UTF-8 (no overlongs, surrogates or code points above U+10FFFF). Returns the byte
// offset of the first invalid sequence, or input.size() if valid.
[[nodiscard]] std::size_t first_invalid_utf8(std::string_view input) noexcept;

// Appends `s` as a TOML basic string, escaping quotes, backslashes and control characters.
void append_basic_string(std::string& out, std::string_view s);

} // namespace mpvx::toml_subset
