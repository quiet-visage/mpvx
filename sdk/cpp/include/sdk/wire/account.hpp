#pragma once

// Passwords and sign-ins (docs/plugin-system-spec.md §10.1, §10.2, §10.9).

#include <map>
#include <string>
#include <vector>

namespace mpvx::plugin::wire {

struct SecretKeyParams {
    std::string key;
};
struct SecretSetParams {
    std::string key, value;
};
struct SecretGetResult {
    std::string value;
};
struct SecretListResult {
    std::vector<std::string> keys;
};
struct AuthBeginResult {
    std::string session, redirect_uri;
};
struct AuthOpenParams {
    std::string session, url;
};
struct AuthOpenResult {
    std::map<std::string, std::string> params;  // of the redirect
};
struct CookiesGetParams {
    std::string url;
};
struct CookiesGetResult {
    std::string site, cookies;  // cookies: Netscape format
};

} // namespace mpvx::plugin::wire
