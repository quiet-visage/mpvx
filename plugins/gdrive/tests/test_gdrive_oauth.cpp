// OAuth: PKCE, authorization URL (docs/google-drive-spec.md §4.3, §12.1).
#include "cloud/oauth.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace mpvx::cloud;

TEST_CASE("PKCE matches the RFC 7636 Appendix B vector", "[gdrive][oauth]") {
    REQUIRE(oauth::challenge_s256("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
    for (int i = 0; i < 20; ++i) {
        const std::string v = oauth::make_verifier();
        REQUIRE(v.size() >= 43);
        REQUIRE(v.size() <= 128);
        REQUIRE(v.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~") == std::string::npos);
    }
    REQUIRE(oauth::make_verifier() != oauth::make_verifier());
    REQUIRE(oauth::base64url("") == "");
    REQUIRE(oauth::base64url("f") == "Zg");
    REQUIRE(oauth::base64url("fo") == "Zm8");
    REQUIRE(oauth::base64url("foo") == "Zm9v");
    REQUIRE(oauth::base64url("\xfb\xff") == "-_8");
}

TEST_CASE("Authorization URL carries every required parameter", "[gdrive][oauth]") {
    Endpoints ep;
    const std::string url = oauth::authorization_url(ep, {"cid.apps.googleusercontent.com", "http://127.0.0.1:5555",
                                                          ScopeSet::ReadAndAppFiles, "CHAL", "STATE", "me@example.com"});
    REQUIRE(url.starts_with("https://accounts.google.com/o/oauth2/v2/auth?"));
    for (const char* part : {"client_id=cid.apps.googleusercontent.com", "redirect_uri=http%3A%2F%2F127.0.0.1%3A5555",
                             "response_type=code", "code_challenge=CHAL", "code_challenge_method=S256", "state=STATE",
                             "access_type=offline", "prompt=select_account%20consent", "login_hint=me%40example.com",
                             "drive.readonly", "drive.file"}) {
        INFO(part);
        REQUIRE(url.find(part) != std::string::npos);
    }
    const std::string full = oauth::authorization_url(ep, {"c", "r", ScopeSet::Full, "x", "y", ""});
    REQUIRE(full.find("auth%2Fdrive&") != std::string::npos);
    REQUIRE(full.find("login_hint") == std::string::npos);
}

TEST_CASE("Granted scopes are read from the token response", "[gdrive][oauth]") {
    auto g = oauth::parse_scopes("https://www.googleapis.com/auth/drive.file https://www.googleapis.com/auth/drive.readonly");
    REQUIRE(g.read);
    REQUIRE(g.write);
    REQUIRE_FALSE(g.full);
    auto r = oauth::parse_scopes("https://www.googleapis.com/auth/drive.readonly openid");
    REQUIRE(r.read);
    REQUIRE_FALSE(r.write);
    REQUIRE(oauth::parse_scopes("https://www.googleapis.com/auth/drive").full);
    REQUIRE_FALSE(oauth::parse_scopes("").read);
}
