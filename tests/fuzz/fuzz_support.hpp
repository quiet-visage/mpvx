#pragma once

// Shared helpers for the fuzz entry points (docs/configuration-ui-spec.md §7.2.2).

#include "mpvx/config_problem.hpp"

#include <cstdint>
#include <cstdio>
#include <string_view>
#include <vector>

// __builtin_trap is reported as a crash, with the input saved, by AFL++, the sanitizers and
// the built-in driver alike.
#define FUZZ_ASSERT(cond)                                                                    \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::fprintf(stderr, "FUZZ_ASSERT failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
            __builtin_trap();                                                                \
        }                                                                                    \
    } while (0)

namespace mpvx::fuzz {

// A problem position lies inside the input (or at EOF): line 1..lines, column 1..len+1, in
// UTF-8 code points, after an optional BOM.
inline bool pos_in_bounds(std::string_view in, const ConfigProblem& p) {
    if (in.starts_with("\xEF\xBB\xBF")) in.remove_prefix(3);
    std::vector<uint32_t> line_len{0};
    for (char ch : in) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == '\n') {
            line_len.push_back(0);
        } else if ((c & 0xC0) != 0x80) {
            ++line_len.back();
        }
    }
    if (p.line < 1 || p.line > line_len.size()) return false;
    return p.column >= 1 && p.column <= line_len[p.line - 1] + 1;
}

} // namespace mpvx::fuzz
