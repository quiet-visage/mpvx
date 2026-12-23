// Fuzz target: which cookies belong to a site (docs/plugin-system-spec.md §10.9, §28.1). Input: an
// address, then a file in Netscape format.
#include "fuzz_support.hpp"
#include "plugin/cookies.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <string>
#include <string_view>

using namespace mpvx::plugin;

namespace {

void check(std::string_view all, std::string_view site) {
    const std::string kept = filter_cookies(all, site);
    FUZZ_ASSERT(kept.size() <= all.size() + 1);  // the last line may have had no end
    FUZZ_ASSERT(kept.empty() || kept.ends_with('\n'));
    std::string_view rest = kept;
    while (!rest.empty()) {
        std::string_view line = rest.substr(0, rest.find('\n'));
        rest.remove_prefix(line.size() + 1);
        FUZZ_ASSERT(all.contains(line));
        FUZZ_ASSERT(std::ranges::count(line, '\t') == 6);
        if (line.starts_with("#HttpOnly_")) line.remove_prefix(10);
        std::string domain(line.substr(0, line.find('\t')));
        std::ranges::transform(domain, domain.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
        // "." in front of both: exactly the site, or below it.
        const std::string end = "." + std::string(site);
        FUZZ_ASSERT((domain.starts_with('.') ? domain : "." + domain).ends_with(end));
    }
    FUZZ_ASSERT(filter_cookies(kept, site) == kept);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    const std::string_view url = text.substr(0, text.find('\n'));
    const std::string_view all = text.substr(std::min(text.size(), url.size() + 1));
    if (const auto site = cookie_site(url)) {
        FUZZ_ASSERT(url.starts_with("http") || url.starts_with("HTTP") || url.size() > 7);
        FUZZ_ASSERT(site->contains('.') && !site->starts_with('.') && !site->ends_with('.'));
        FUZZ_ASSERT(cookie_site("https://" + *site) == site);
        FUZZ_ASSERT(cookie_site("https://www." + *site + "/x") == site);
        check(all, *site);
    }
    check(all, "youtube.com");
    return 0;
}
