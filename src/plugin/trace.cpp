#include "plugin/trace.hpp"

#include "sdk/json.hpp"

#include <algorithm>
#include <array>

namespace mpvx::plugin {

namespace {

// "value" also hides harmless settings. That is better than a list that misses something.
constexpr auto kSecretMembers = std::to_array<std::string_view>({"headers", "cookies", "value", "code", "code_verifier", "token",
                                                                 "access_token", "refresh_token", "password", "secret", "client_secret"});

void hide(glz::generic& v) {
    if (v.is_object()) {
        for (auto& [name, member] : v.get_object()) {
            if (std::ranges::contains(kSecretMembers, name) && !member.is_number() && !member.is_boolean() && !member.is_null()) {
                member = std::string("«redacted»");
            } else {
                hide(member);
            }
        }
    } else if (v.is_array()) {
        for (auto& element : v.get_array()) hide(element);
    }
}

} // namespace

std::string redact(std::string_view line) {
    while (line.ends_with('\n')) line.remove_suffix(1);
    glz::generic v;
    if (sdk::json::read_into<sdk::json::kStrictRead>(v, line)) {
        // Broken, so it can't be searched. A log line is the plugin's own business.
        return line.starts_with('{') ? std::format("«{} bytes that aren't valid JSON»", line.size()) : std::string(line);
    }
    hide(v);
    return sdk::json::write(v);
}

} // namespace mpvx::plugin
