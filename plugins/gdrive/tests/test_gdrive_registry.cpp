// The files of accounts and clients (docs/google-drive-spec.md §4, §12.1).
#include "cloud/accounts.hpp"
#include "fixtures.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace mpvx;
using namespace mpvx::cloud;

TEST_CASE("client_secret.json import validation", "[gdrive][accounts]") {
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

TEST_CASE("Registry persists without secrets", "[gdrive][accounts]") {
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

TEST_CASE("Registry: what another window has changed", "[gdrive][accounts]") {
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

TEST_CASE("Registry file: two windows change it at the same time", "[gdrive][accounts]") {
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
