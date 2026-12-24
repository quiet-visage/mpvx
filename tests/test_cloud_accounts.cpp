// Clients, accounts, sign-in and the account state machine (docs/google-drive-spec.md §4, §12.1).
#include "cloud/accounts.hpp"
#include "cloud/secret_store.hpp"
#include "support/cloud_test_util.hpp"
#include "support/fake_google.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace mpvx;
using namespace mpvx::cloud;

namespace {

template <typename T>
cloud::Result<T> await(const std::function<void(Callback<T>)>& start, std::chrono::seconds timeout = std::chrono::seconds(15)) {
    auto p = std::make_shared<std::promise<cloud::Result<T>>>();
    auto f = p->get_future();
    start([p](cloud::Result<T> r) { p->set_value(std::move(r)); });
    if (f.wait_for(timeout) != std::future_status::ready) return fail(ErrorCode::Timeout, "test timeout");
    return f.get();
}

CloudOptions options(test::FakeGoogle& g, const std::filesystem::path& dir) {
    CloudOptions o;
    o.state_dir = dir / "state";
    o.cache_dir = dir / "cache";
    o.endpoints = g.endpoints();
    o.force_file_secrets = true;
    o.open_browser = test::fake_browser(g);
    o.backoff_scale = 0.0;
    o.signin_timeout_s = 10;
    return o;
}

// Puts a directory first on PATH while it lives.
struct PathPrefix {
    std::string old{std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin:/bin"};
    explicit PathPrefix(const std::filesystem::path& dir) {
        ::setenv("PATH", (dir.string() + ":" + old).c_str(), 1);
    }
    ~PathPrefix() { ::setenv("PATH", old.c_str(), 1); }
    PathPrefix(const PathPrefix&) = delete;
    PathPrefix& operator=(const PathPrefix&) = delete;
};

} // namespace

TEST_CASE("client_secret.json import validation", "[cloud][accounts]") {
    auto ok = parse_client_secret_json(test::read_fixture("client_secret_installed.json"));
    REQUIRE(ok);
    REQUIRE(ok->client_id.ends_with(".apps.googleusercontent.com"));
    REQUIRE(ok->client_secret == "GOCSPX-exampleSecret");
    REQUIRE(ok->project_id == "my-mpvx");
    auto web = parse_client_secret_json(test::read_fixture("client_secret_web.json"));
    REQUIRE(web.error().message == "This is a Web application client. Create a Desktop app client instead.");
    REQUIRE_FALSE(parse_client_secret_json("{not json"));
    REQUIRE_FALSE(parse_client_secret_json(R"({"installed":{"client_id":"abc","client_secret":"x"}})"));
    REQUIRE_FALSE(parse_client_secret_json(R"({"installed":{"client_id":"a.apps.googleusercontent.com","client_secret":""}})"));
    REQUIRE(validate_manual_client(" 12-x.apps.googleusercontent.com ", " s ")->client_secret == "s");
    REQUIRE_FALSE(validate_manual_client("x.apps.googleusercontent.com/../", "s"));
}

TEST_CASE("Registry persists without secrets", "[cloud][accounts]") {
    Registry r;
    r.clients.push_back({"c1", "1-x.apps.googleusercontent.com", "proj"});
    Account a;
    a.id = "01234";
    a.client = "c1";
    a.email = "me@example.com";
    a.can_read = a.can_write = true;
    a.app_folders = {"F1"};
    a.state = AccountState::Connected;
    r.accounts.push_back(a);
    r.default_target = SaveTarget{"01234", "F1", "mpvx"};
    const std::string s = serialize_registry(r);
    REQUIRE(s.find("secret") == std::string::npos);
    REQUIRE(s.find("token") == std::string::npos);
    Registry back = parse_registry(s);
    REQUIRE(back.clients.size() == 1);
    REQUIRE(back.accounts.size() == 1);
    REQUIRE(back.accounts[0].state == AccountState::NeedsSignIn);  // runtime only
    REQUIRE(back.accounts[0].app_folders == std::vector<std::string>{"F1"});
    REQUIRE(back.default_target->folder_id == "F1");
    // Accounts naming unknown clients or bad IDs are dropped.
    REQUIRE(parse_registry(R"({"version":1,"clients":[],"accounts":[{"id":"x","client":"c9","email":"e"}]})").accounts.empty());
}

TEST_CASE("Registry: what another window has changed", "[cloud][accounts]") {
    const auto client = [](std::string slug, std::string number) { return OAuthClient{std::move(slug), number + "-x.apps.googleusercontent.com", "Client " + number}; };
    const auto account = [](std::string id, std::string of) {
        Account a;
        a.id = std::move(id);
        a.client = std::move(of);
        a.can_read = true;
        a.last_used_at = 100;
        a.state = AccountState::Connected;
        return a;
    };
    using Ids = std::vector<std::string>;
    Registry mine;
    mine.clients = {client("c1", "1")};
    mine.accounts = {account("both", "c1"), account("gone", "c1"), account("access", "c1"), account("works", "c1"), account("leaving", "c1")};
    mine.accounts[0].email = "new@example.com";
    mine.accounts[0].quota_limit = 5;
    mine.accounts[0].last_used_at = 300;
    mine.accounts[3].state = AccountState::NeedsSignIn;
    mine.accounts[4].state = AccountState::Removing;

    Registry theirs = mine;
    REQUIRE_FALSE(take_over(mine, parse_registry(serialize_registry(theirs))).any);
    REQUIRE(mine.account("both")->state == AccountState::Connected);

    theirs.clients.push_back(client("c2", "2"));
    std::erase_if(theirs.accounts, [](const Account& a) { return a.id == "gone"; });
    theirs.accounts.push_back(account("new", "c2"));
    theirs.account("both")->email = "old@example.com";
    theirs.account("both")->last_used_at = 200;
    theirs.account("both")->mpvx_folder_id = "F1";
    theirs.account("access")->can_write = true;
    theirs.account("works")->last_used_at = 200;
    theirs.account("leaving")->can_write = true;
    theirs.default_target = SaveTarget{"new", "", "mpvx"};
    const RegistryNews news = take_over(mine, parse_registry(serialize_registry(theirs)));
    REQUIRE(news.any);
    REQUIRE(news.added == Ids{"new"});
    REQUIRE(news.removed == Ids{"gone"});
    REQUIRE(news.renewed == Ids{"access", "works"});
    REQUIRE(mine.clients.size() == 2);
    REQUIRE(mine.default_target->account == "new");
    for (const char* id : {"new", "access", "works"}) REQUIRE(mine.account(id)->state == AccountState::Refreshing);
    REQUIRE(mine.account("leaving")->state == AccountState::Removing);
    const Account& both = *mine.account("both");
    REQUIRE(both.state == AccountState::Connected);
    REQUIRE(both.email == "new@example.com");
    REQUIRE(both.quota_limit == 5);
    REQUIRE(both.last_used_at == 300);
    REQUIRE(both.mpvx_folder_id == "F1");
}

TEST_CASE("Registry file: two windows change it at the same time", "[cloud][accounts]") {
    const test::TempDir tmp("registry_file");
    const auto path = tmp.path / "state" / "cloud-accounts.json";
    struct Window {
        RegistryFile file;
        std::mutex mu{};
        Registry registry{};
    };
    Window a{RegistryFile(path)}, b{RegistryFile(path)};
    const auto add_clients = [](Window& w, int from) {
        for (int i = from; i < from + 15; ++i) {
            (void)w.file.change(w.mu, w.registry, [&](Registry& r) { r.clients.push_back({r.next_client_slug(), std::format("{}-x.apps.googleusercontent.com", i), ""}); });
        }
    };
    {
        std::jthread one(add_clients, std::ref(a), 0), two(add_clients, std::ref(b), 100);
    }
    REQUIRE(a.file.change(a.mu, a.registry, {}).any == (a.registry.clients.size() < 30));
    std::set<std::string> slugs;
    for (const auto& c : a.registry.clients) slugs.insert(c.id);
    REQUIRE(slugs.size() == 30);
    REQUIRE(read_registry(path)->clients.size() == 30);

    // A file that is gone or damaged doesn't take anything away.
    for (const bool damaged : {true, false}) {
        if (damaged) std::ofstream(path) << "{\"version\":1,\"cli";
        else std::filesystem::remove(path);
        REQUIRE_FALSE(a.file.change(a.mu, a.registry, {}).any);
        REQUIRE(a.registry.clients.size() == 30);
    }
    // What couldn't be saved is saved with the next change.
    std::filesystem::create_directories(path / "in-the-way");
    (void)a.file.change(a.mu, a.registry, [](Registry& r) { r.clients[0].label = "First"; });
    std::filesystem::remove_all(path);
    std::ofstream(path) << serialize_registry({});
    (void)a.file.change(a.mu, a.registry, [](Registry& r) { r.clients[1].label = "Second"; });
    REQUIRE(read_registry(path)->clients.size() == 30);
    REQUIRE(read_registry(path)->clients[0].label == "First");
}

TEST_CASE("Two windows with Google Drive know each other's accounts", "[cloud][accounts][service]") {
    test::TempDir tmp("two_windows");
    test::FakeGoogle g;
    g.set_user("me1", "me@example.com");
    auto one = CloudService::create(options(g, tmp.path)), two = CloudService::create(options(g, tmp.path));
    const auto connected = [](CloudService& s, std::string_view id) {
        const auto a = s.account(id);
        return a && a->state == AccountState::Connected;
    };
    REQUIRE(await<std::string>([&](Callback<std::string> cb) { one->import_client(test::read_fixture("client_secret_installed.json"), cb); }) == "c1");
    REQUIRE(await<Account>([&](Callback<Account> cb) { one->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); }));
    two->refresh(true);  // the user goes to the other window
    REQUIRE(test::wait_until([&] { return connected(*two, "me1"); }));

    // Whatever that one saves, the first one's account stays.
    g.set_user("you2", "you@example.com");
    REQUIRE(await<Account>([&](Callback<Account> cb) { two->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); }));
    one->rename_client("c1", "Mine");
    REQUIRE(one->accounts().size() == 2);
    REQUIRE(read_registry(tmp.path / "state/cloud-accounts.json")->accounts.size() == 2);
    REQUIRE(test::wait_until([&] { return connected(*one, "you2"); }));

    REQUIRE(await<void>([&](Callback<void> cb) { one->remove_account("me1", cb); }));
    two->refresh(true);
    REQUIRE(test::wait_until([&] { return two->accounts().size() == 1; }));
    REQUIRE(two->clients().at(0).label == "Mine");
    two->mark_library_setup("you2");
    REQUIRE(read_registry(tmp.path / "state/cloud-accounts.json")->accounts.size() == 1);
    one->shutdown();
    two->shutdown();
}

TEST_CASE("Sign-in, restart and removal against fake Google", "[cloud][accounts][service]") {
    test::TempDir tmp("signin");
    test::FakeGoogle g;
    g.set_user("01234567890123456789", "me@example.com");
    {
        auto svc = CloudService::create(options(g, tmp.path));
        auto slug = await<std::string>([&](Callback<std::string> cb) {
            svc->import_client(test::read_fixture("client_secret_installed.json"), cb);
        });
        REQUIRE(slug);
        REQUIRE(*slug == "c1");
        // Same client_id again updates the secret instead of adding a client.
        REQUIRE(await<std::string>([&](Callback<std::string> cb) {
            svc->import_client(test::read_fixture("client_secret_installed.json"), cb);
        }) == "c1");
        REQUIRE(svc->clients().size() == 1);

        auto acct = await<Account>([&](Callback<Account> cb) { svc->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); });
        REQUIRE(acct);
        REQUIRE(acct->email == "me@example.com");
        REQUIRE(acct->can_read);
        REQUIRE(acct->can_write);
        REQUIRE(svc->account(acct->id)->state == AccountState::Connected);
        REQUIRE(svc->keyring_fallback());
        REQUIRE(svc->default_target()->account == acct->id);
        // The token request carried PKCE and the client secret; the callback state matched.
        bool saw_exchange = false;
        for (const auto& r : g.requests()) {
            if (r.path == "/token" && r.body.find("grant_type=authorization_code") != std::string::npos) {
                saw_exchange = r.body.find("code_verifier=") != std::string::npos &&
                               r.body.find("client_secret=GOCSPX-exampleSecret") != std::string::npos;
            }
        }
        REQUIRE(saw_exchange);
        // Signing in the same account again is a reconnect, not a duplicate.
        REQUIRE(await<Account>([&](Callback<Account> cb) { svc->sign_in("c1", acct->id, ScopeSet::ReadAndAppFiles, cb); }));
        REQUIRE(svc->accounts().size() == 1);
        svc->shutdown();
    }
    // Secrets live only in the 0600 file, never in cloud-accounts.json.
    {
        std::ifstream in(tmp.path / "state" / "cloud-accounts.json");
        std::stringstream ss;
        ss << in.rdbuf();
        REQUIRE(ss.str().find("rt-1") == std::string::npos);
        REQUIRE(ss.str().find("GOCSPX") == std::string::npos);
        FileSecretStore fs(tmp.path / "state" / "cloud-secrets.json");
        REQUIRE(fs.get(kSecretRefresh, "01234567890123456789") == "rt-1");
    }
    // Restart: Connected again without a browser (refresh-token grant).
    const int before = g.refreshes();
    {
        auto o = options(g, tmp.path);
        o.open_browser = [](const std::string&) { FAIL("no browser expected"); };
        auto svc = CloudService::create(o);
        REQUIRE(test::wait_until([&] {
            auto a = svc->account("01234567890123456789");
            return a && a->state == AccountState::Connected;
        }));
        REQUIRE(g.refreshes() == before + 1);
        REQUIRE(svc->account("01234567890123456789")->quota_limit > 0);
        svc->shutdown();
    }
    // invalid_client: every account on the client needs to sign in, with the client message.
    {
        g.fail_token("invalid_client");
        auto svc = CloudService::create(options(g, tmp.path));
        REQUIRE(test::wait_until([&] {
            auto a = svc->account("01234567890123456789");
            return a && a->state == AccountState::NeedsSignIn;
        }));
        REQUIRE(svc->account("01234567890123456789")->status_message == "Your OAuth client was deleted or its secret changed.");
        svc->shutdown();
    }
    // invalid_grant isolates the account; removal revokes and forgets it.
    {
        g.fail_token("invalid_grant");
        auto svc = CloudService::create(options(g, tmp.path));
        REQUIRE(test::wait_until([&] {
            auto a = svc->account("01234567890123456789");
            return a && a->state == AccountState::NeedsSignIn;
        }));
        REQUIRE(await<void>([&](Callback<void> cb) { svc->remove_account("01234567890123456789", cb); }));
        REQUIRE(svc->accounts().empty());
        REQUIRE(g.count("POST", "/revoke") >= 1);
        FileSecretStore fs(tmp.path / "state" / "cloud-secrets.json");
        REQUIRE(fs.get(kSecretRefresh, "01234567890123456789").error().code == ErrorCode::NotFound);
        // A client with no accounts can be removed; its secret goes too.
        REQUIRE(await<void>([&](Callback<void> cb) { svc->remove_client("c1", cb); }));
        REQUIRE(svc->clients().empty());
        svc->shutdown();
    }
}

TEST_CASE("Sign-in edge cases: partial scopes, no scopes, Workspace block", "[cloud][accounts][service]") {
    test::TempDir tmp("signin_edges");
    test::FakeGoogle g;
    auto svc = CloudService::create(options(g, tmp.path));
    REQUIRE(await<std::string>([&](Callback<std::string> cb) { svc->import_client(test::read_fixture("client_secret_installed.json"), cb); }));

    g.set_granted_scope("https://www.googleapis.com/auth/drive.file");
    auto a = await<Account>([&](Callback<Account> cb) { svc->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); });
    REQUIRE(a);
    REQUIRE_FALSE(a->can_read);
    REQUIRE(a->can_write);

    g.set_granted_scope("openid");
    auto none = await<Account>([&](Callback<Account> cb) { svc->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); });
    REQUIRE(none.error().message == "mpvx needs at least read access to your Drive.");
    svc->shutdown();

    auto o = options(g, tmp.path);
    o.open_browser = test::fake_browser(g, "admin_policy_enforced");
    auto svc2 = CloudService::create(o);
    auto blocked = await<Account>([&](Callback<Account> cb) { svc2->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); });
    REQUIRE_FALSE(blocked);
    REQUIRE(blocked.error().message.find("Your organization blocks apps") != std::string::npos);
    svc2->shutdown();

    // Cancel stops the wait.
    auto o3 = options(g, tmp.path);
    o3.open_browser = [](const std::string&) {};
    auto svc3 = CloudService::create(o3);
    auto p = std::make_shared<std::promise<cloud::Result<Account>>>();
    svc3->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, [p](cloud::Result<Account> r) { p->set_value(std::move(r)); });
    REQUIRE(test::wait_until([&] { return svc3->signing_in(); }));
    svc3->cancel_sign_in();
    auto f = p->get_future();
    REQUIRE(f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE(f.get().error().code == ErrorCode::Cancelled);
    REQUIRE_FALSE(svc3->signing_in());
    svc3->shutdown();
}

TEST_CASE("A Drive sync with nothing new never rescans the library", "[cloud][accounts][service]") {
    test::TempDir tmp("quietsync");
    test::FakeGoogle g;
    g.set_user("01234567890123456789", "me@example.com");
    g.set_root_id("ROOT");
    g.add_file({.id = "V1", .name = "Show.S01E01.mkv", .mime = "application/octet-stream", .parents = {"ROOT"}, .content = "abc"});
    // A yt-dlp that starts slowly must not delay the startup notification into the checks below.
    std::filesystem::create_directories(tmp.path / "bin");
    std::ofstream(tmp.path / "bin" / "yt-dlp") << "#!/bin/sh\nsleep 0.8\necho 2026.01.01\n";
    std::filesystem::permissions(tmp.path / "bin" / "yt-dlp", std::filesystem::perms::owner_all);
    const PathPrefix path(tmp.path / "bin");
    auto svc = CloudService::create(options(g, tmp.path));
    std::atomic<int> notified{0};
    svc->set_on_library_changed([&] { ++notified; });
    REQUIRE(await<std::string>([&](Callback<std::string> cb) {
        svc->import_client(test::read_fixture("client_secret_installed.json"), cb);
    }));
    auto acct = await<Account>([&](Callback<Account> cb) { svc->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); });
    REQUIRE(acct);

    // Adding the root runs the first (full) scan, which publishes.
    REQUIRE(svc->make_source(std::format("gdrive://{}/root", acct->id)));
    REQUIRE(test::wait_until([&] { return g.count("GET", "/drive/v3/changes/startPageToken") >= 1 && notified > 0; }));
    auto sync_once = [&] {
        const int before = g.count("GET", "/drive/v3/changes");
        svc->refresh(true);
        REQUIRE(test::wait_until([&] { return g.count("GET", "/drive/v3/changes") > before; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));  // the notify would follow the reply
    };
    sync_once();  // settles the full scan's last page
    const int settled = notified.load();

    // Focus refreshes with no changes: no library notification (no rescan, no picker rebuild).
    sync_once();
    sync_once();
    REQUIRE(notified == settled);

    // A real change still publishes.
    g.update_file({.id = "V2", .name = "Show.S01E02.mkv", .mime = "application/octet-stream", .parents = {"ROOT"}, .content = "abc"});
    svc->refresh(true);
    REQUIRE(test::wait_until([&] { return notified > settled; }));
    svc->shutdown();
}

TEST_CASE("An unreadable secret store mid-session doesn't sign the account out", "[cloud][accounts][service][regression]") {
    test::TempDir tmp("relock");
    test::FakeGoogle g;
    g.set_user("01234567890123456789", "me@example.com");
    g.set_access_ttl(301);  // usable for 1 s (tokens are renewed 300 s early)
    auto expire_token = [] { std::this_thread::sleep_for(std::chrono::milliseconds(1100)); };
    auto svc = CloudService::create(options(g, tmp.path));
    REQUIRE(await<std::string>([&](Callback<std::string> cb) {
        svc->import_client(test::read_fixture("client_secret_installed.json"), cb);
    }));
    auto acct = await<Account>([&](Callback<Account> cb) { svc->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); });
    REQUIRE(acct);
    const int first = g.refreshes();
    expire_token();
    svc->refresh(true);
    REQUIRE(test::wait_until([&] { return g.refreshes() > first; }));

    // The keyring locks again: the file store stands in for it by becoming unreadable.
    std::ofstream(tmp.path / "state" / "cloud-secrets.json", std::ios::trunc) << "{locked";
    const int before = g.refreshes();
    expire_token();
    svc->refresh(true);
    REQUIRE(test::wait_until([&] { return g.refreshes() > before; }, std::chrono::seconds(3)));
    REQUIRE(svc->account(acct->id)->state == AccountState::Connected);
    svc->shutdown();
}

TEST_CASE("A secret store that can't be read is not reported as a deleted client", "[cloud][accounts][service][regression]") {
    test::TempDir tmp("lockedstart");
    test::FakeGoogle g;
    g.set_user("01234567890123456789", "me@example.com");
    g.set_access_ttl(301);  // usable for 1 s (tokens are renewed 300 s early)
    auto expire_token = [] { std::this_thread::sleep_for(std::chrono::milliseconds(1100)); };
    auto svc = CloudService::create(options(g, tmp.path));
    REQUIRE(await<std::string>([&](Callback<std::string> cb) {
        svc->import_client(test::read_fixture("client_secret_installed.json"), cb);
    }));
    const auto secrets = tmp.path / "state" / "cloud-secrets.json";
    auto acct = await<Account>([&](Callback<Account> cb) { svc->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); });
    REQUIRE(acct);
    const std::string good = test::read_text(secrets);

    // The client secret is first needed by the next refresh, when the store can't be read.
    std::ofstream(secrets, std::ios::trunc) << "{locked";
    expire_token();
    svc->refresh(true);
    REQUIRE(test::wait_until([&] { return svc->account(acct->id)->state != AccountState::Connected; }));
    REQUIRE(svc->account(acct->id)->status_message.find("deleted") == std::string::npos);

    // Readable again: Refresh reconnects without a new sign-in.
    std::ofstream(secrets, std::ios::trunc) << good;
    svc->refresh(true);
    REQUIRE(test::wait_until([&] { return svc->account(acct->id)->state == AccountState::Connected; }));
    svc->shutdown();
}
