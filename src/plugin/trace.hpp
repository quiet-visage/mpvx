#pragma once

// The messages that --plugin-dev prints (docs/plugin-system-spec.md §16).

#include <string>
#include <string_view>

namespace mpvx::plugin {

// The message with secrets, codes, cookies and HTTP headers replaced by «redacted».
[[nodiscard]] std::string redact(std::string_view line);

} // namespace mpvx::plugin
