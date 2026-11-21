// Prints the fuzzing dictionary (AFL format) from the reflected schema, so it can never drift
// from the code: every section name, key and enum spelling, plus TOML punctuation
// (docs/configuration-ui-spec.md §7.2.2). Generated at build time into config.dict.

#include "mpvx/config.hpp"

#include <cstdio>
#include <format>
#include <print>
#include <set>
#include <string>
#include <string_view>

namespace {

std::string escape(std::string_view s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20 || c >= 0x7f) {
            out += std::format("\\x{:02x}", c);
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    std::set<std::string> tokens;
    for (const mpvx::FieldMeta& f : mpvx::config_fields()) {
        tokens.insert(f.section);
        tokens.insert(std::format("[{}]", f.section));
        tokens.insert(f.key);
        tokens.insert(std::format("{} = ", f.key));
        for (const char* n : f.choice_names) tokens.insert(std::format("\"{}\"", n));
        if (f.has_range) {
            tokens.insert(std::format("{}", f.min));
            tokens.insert(std::format("{}", f.max));
        }
    }
    for (std::string_view t : {"schema = 1\n", "schema = 99\n", "true", "false", "[", "]", "[[", "=", ",", "#", "\"",
                               "\\\"", "\\\\", "\\n", "\\t", "\\u00e9", "\\ud800", "\"\"\"", "'", "{", "}", ".",
                               "_", "1e308", "1e-400", "-0.0", "9223372036854775808", "\r\n", "\xEF\xBB\xBF",
                               "[\"jpn\", \"eng\"]", "\n", "keybinds", "[keybinds]"}) {
        tokens.insert(std::string(t));
    }
    std::FILE* out = argc > 1 ? std::fopen(argv[1], "w") : stdout;
    if (out == nullptr) return 1;
    int i = 0;
    for (const std::string& t : tokens) std::println(out, "kw{}=\"{}\"", i++, escape(t));
    if (out != stdout) std::fclose(out);
    return 0;
}
