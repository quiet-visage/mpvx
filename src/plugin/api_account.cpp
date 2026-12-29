// Passwords and sign-ins (docs/plugin-system-spec.md §10.1, §10.2, §10.9).
#include "plugin/api.hpp"
#include "plugin/cookies.hpp"
#include "plugin/dialogs.hpp"
#include "plugin/manifest.hpp"
#include "plugin/secrets.hpp"
#include "plugin/sign_in.hpp"
#include "sdk/wire/account.hpp"
#include "sdk/wire/codec.hpp"

#include <array>
#include <format>
#include <memory>
#include <utility>

namespace mpvx::plugin {

namespace {

[[nodiscard]] std::function<void(Result<void>)> done(Call& call) {
    return [reply = std::move(call.reply)](const Result<void>& r) { r ? reply(Json("null")) : reply(std::unexpected(r.error())); };
}
void refuse_key(const Call& call) { call.reply(fail(ErrorCode::InvalidParams, "\"key\" is 1 to 128 letters, digits, \".\", \"_\" or \"-\".")); }

void get(ApiContext& c, Call call) {
    auto p = wire::decode<wire::SecretKeyParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (!is_secret_key(p->key)) return refuse_key(call);
    c.secrets.get(call.id, std::move(p->key), [reply = std::move(call.reply)](Result<std::string> r) {
        r ? reply(wire::encode(wire::SecretGetResult{std::move(*r)})) : reply(std::unexpected(r.error()));
    });
}

void set(ApiContext& c, Call call) {
    auto p = wire::decode<wire::SecretSetParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (!is_secret_key(p->key)) return refuse_key(call);
    if (p->value.size() > kMaxSecretBytes) return call.reply(fail(ErrorCode::InvalidParams, std::format("\"value\" has at most {} bytes.", kMaxSecretBytes)));
    c.secrets.set(call.id, call.name, std::move(p->key), std::move(p->value), done(call));
}

void erase(ApiContext& c, Call call) {
    auto p = wire::decode<wire::SecretKeyParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (!is_secret_key(p->key)) return refuse_key(call);
    c.secrets.erase(call.id, std::move(p->key), done(call));
}

void list(ApiContext& c, Call call) {
    c.secrets.keys(call.id, [reply = std::move(call.reply)](const Result<std::vector<std::string>>& r) {
        // Not by value: moving out of it makes GCC 16 warn about uninitialized memory in Release builds.
        if (!r) return reply(std::unexpected(r.error()));
        reply(wire::encode(wire::SecretListResult{*r}));
    });
}

void begin(ApiContext& c, Call call) {
    if (const auto may = may_ask(c, call); !may) return call.reply(std::unexpected(may.error()));
    const auto begun = c.sign_in.begin(call.id);
    if (!begun) return call.reply(std::unexpected(begun.error()));
    call.reply(wire::encode(wire::AuthBeginResult{begun->session, begun->redirect_uri}));
}

void open(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::AuthOpenParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (const auto may = may_ask(c, call); !may) return call.reply(std::unexpected(may.error()));
    // Closed when the answer arrives; the answer can also be there at once.
    const auto dialog = std::make_shared<std::uint64_t>(0);
    const auto waiting = std::make_shared<bool>(true);
    c.sign_in.open(call.id, p->session, p->url, call.manifest->auth_hosts, c.app.open_url, [&c, dialog, waiting, reply = std::move(call.reply)](Result<QueryParams> r) {
        *waiting = false;
        c.dialogs.withdraw(*dialog);
        r ? reply(wire::encode(wire::AuthOpenResult{std::move(*r)})) : reply(std::unexpected(r.error()));
    });
    if (!*waiting) return;
    Prompt d;
    d.kind = Prompt::Kind::SignIn;
    d.plugin = call.id;
    d.plugin_name = call.name;
    d.title = std::format("Sign in to {}", call.name);
    d.text = "Finish signing in in your browser, then return to mpvx.";
    d.link = p->url;
    *dialog = c.dialogs.show(std::move(d), std::move(call.request), [&c, id = call.id](const Result<PromptAnswer>&) { c.sign_in.cancel(id); });
}

using Reply = std::function<void(Result<Json>)>;

void send_cookies(ApiContext& c, BrowserSignIn browser, std::string site, Reply reply) {
    c.cookies.read(std::move(browser), site, [site, reply = std::move(reply)](Result<std::string> r) {
        r ? reply(wire::encode(wire::CookiesGetResult{site, std::move(*r)})) : reply(std::unexpected(r.error()));
    });
}

void cookies(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::CookiesGetParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    const auto site = cookie_site(p->url);
    if (!site) return call.reply(fail(ErrorCode::InvalidParams, "\"url\" isn't a web address of a site."));
    BrowserSignIn browser = c.browser(call.id);
    if (browser.browser.empty()) return call.reply(fail(ErrorCode::NotFound, "no browser is chosen", "Choose a browser in Settings › Plugins."));
    if (browser.needs_profile && browser.profile.empty()) {
        return call.reply(fail(ErrorCode::Unavailable, "no profile is chosen", "Choose your browser's profile folder in Settings › Plugins."));
    }
    std::string grant = cookie_grant(*site, browser);
    if (c.granted(call.id, grant)) return send_cookies(c, std::move(browser), *site, std::move(call.reply));
    if (const auto may = may_ask(c, call); !may) return call.reply(std::unexpected(may.error()));
    Prompt d;
    d.kind = Prompt::Kind::Confirm;
    d.plugin = call.id;
    d.plugin_name = call.name;
    d.title = std::format("Let {} use your {} sign-in from {}?", call.name, *site, browser.name);
    d.text = "It can then do anything you can do on that site.";
    d.submit = "Allow";
    (void)c.dialogs.show(std::move(d), std::move(call.request),
                         [&c, id = call.id, site = *site, browser, grant, reply = std::move(call.reply)](const Result<PromptAnswer>& a) {
                             if (!a) return reply(std::unexpected(a.error()));
                             if (!a->accepted) return reply(fail(ErrorCode::Cancelled, "the user refused"));
                             c.grant(id, grant);
                             send_cookies(c, browser, site, reply);
                         });
}

} // namespace

std::span<const Method> account_methods() {
    static const std::array methods{
        Method{"secrets.get", {Permission::Secrets}, get},
        Method{"secrets.set", {Permission::Secrets}, set},
        Method{"secrets.delete", {Permission::Secrets}, erase},
        Method{"secrets.list", {Permission::Secrets}, list},
        Method{"auth.begin", {Permission::SignIn}, begin},
        Method{"auth.open", {Permission::SignIn}, open},
        Method{"cookies.get", {Permission::BrowserCookies}, cookies},
    };
    return methods;
}

} // namespace mpvx::plugin
