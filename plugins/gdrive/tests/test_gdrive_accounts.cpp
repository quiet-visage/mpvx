// Google Drive plugin: OAuth clients, sign-ins and accounts (docs/plugin-system-spec.md §13.2,
// docs/google-drive-spec.md §4).
#include "cloud/accounts.hpp"
#include "fake_mpvx.hpp"
#include "gdrive/page.hpp"

#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <mutex>

using namespace mpvx;
using namespace mpvx::test;
using plugin::ErrorCode;
using Texts = std::vector<std::string>;

TEST_CASE("Drive plugin: from nothing to a connected account", "[gdrive][accounts]") {
    FakeMpvx m;
    m.start();
    REQUIRE(wait_until([&] { return m.sections() == Texts{"Connect Google Drive"}; }));
    REQUIRE(m.buttons("Download the JSON and import it here.") == Texts{"Import client_secret.json…", "Enter by hand…"});
    REQUIRE(m.run("open-step", R"({"step":"2"})") == R"({"open_url":"https://console.cloud.google.com/apis/library/drive.googleapis.com"})");
    REQUIRE(m.refused("open-step", R"({"step":"9"})") == "This page isn't known.");
    REQUIRE(m.refused("sign-in").starts_with("Import an OAuth client first"));

    m.will_not("ui.pick_file");
    REQUIRE(m.run("import-client").error().code == ErrorCode::Cancelled);
    m.will("ui.pick_file", R"({"name":"x.json","data":"e30="})");
    REQUIRE_FALSE(m.refused("import-client").empty());
    m.will("ui.pick_file", std::format(R"({{"name":"client_secret.json","data":"{}"}})", client_file()));
    REQUIRE(m.refused("import-client") == "");
    REQUIRE(m.password("client." + kClientId) == "GOCSPX-one");
    REQUIRE(wait_until([&] { return m.sections() == Texts{"Accounts", "OAuth clients"}; }));
    REQUIRE(m.buttons("No accounts yet") == Texts{"Add account…"});

    m.will_sign_in();
    REQUIRE(m.refused("sign-in") == "");
    REQUIRE(m.opened.starts_with("https://accounts.google.com/o/oauth2/v2/auth?"));
    REQUIRE(query_value(m.opened, "client_id") == kClientId);
    REQUIRE(query_value(m.opened, "redirect_uri") == "http://127.0.0.1:1234");
    REQUIRE(query_value(m.opened, "state").size() >= 22);
    REQUIRE(query_value(m.opened, "code_challenge_method") == "S256");
    REQUIRE(query_value(m.opened, "scope").contains("drive.readonly"));
    REQUIRE(m.password("refresh.me1") == "rt-1");
    REQUIRE(m.said("Connected me@example.com."));

    // Its folder for videos joins the library, once.
    REQUIRE(wait_until([&] { return m.folders().size() == 1; }));
    const std::string folder = m.folders()[0];
    REQUIRE(folder.starts_with("gdrive://me1/folder/fold"));
    REQUIRE(m.root(folder)->name == "mpvx");
    REQUIRE(m.root(folder)->state == "ready");
    REQUIRE(m.root(folder)->detail == "me@example.com");
    REQUIRE(wait_until([&] { return m.sections() == Texts{"Accounts", "Library", "Saving", "OAuth clients"}; }));
    REQUIRE(m.row("Me")->state == "Connected · default");
    REQUIRE(m.buttons("Me") == Texts{"Allow saving to any folder…", "Remove…"});
    REQUIRE(m.wrong == "");

    // After a restart nothing has to be done, and a folder that the user removed stays away.
    REQUIRE(m.stop() == 0);
    m.user.clear();
    m.start();
    REQUIRE(wait_until([&] { return m.state_of("me1") == "ready"; }));
    REQUIRE(wait_until([&] { return m.row("Me") && m.row("Me")->state == "Connected · default"; }));
    REQUIRE(m.folders().empty());
    // No password in a file.
    const std::string file = read_text(m.tmp.path / "state/cloud-accounts.json");
    REQUIRE(file.contains("me@example.com"));
    REQUIRE_FALSE(file.contains("rt-1"));
    REQUIRE_FALSE(file.contains("GOCSPX"));
}

TEST_CASE("Drive plugin: a client entered by hand, renamed and removed", "[gdrive][accounts]") {
    FakeMpvx m;
    m.start();
    m.will("ui.form", R"({"values":{"client_id":"nonsense","client_secret":"x","name":""}})");
    REQUIRE_FALSE(m.refused("enter-client").empty());
    m.will("ui.form", std::format(R"({{"values":{{"client_id":"{}","client_secret":"GOCSPX-two","name":""}}}})", kClientId));
    REQUIRE(m.refused("enter-client") == "");
    REQUIRE(m.password("client." + kClientId) == "GOCSPX-two");
    REQUIRE(wait_until([&] { return m.row("Google Cloud project").has_value(); }));
    const std::string args = m.row("Google Cloud project")->actions->at(0).args->str;
    m.will("ui.form", R"({"values":{"name":"Mine"}})");
    REQUIRE(m.refused("rename-client", args) == "");
    REQUIRE(wait_until([&] { return m.row("Mine").has_value(); }));
    REQUIRE(m.buttons("Mine") == Texts{"Rename…", "Remove"});
    REQUIRE(m.refused("remove-client", args) == "");
    REQUIRE(m.password("client." + kClientId) == "");
    REQUIRE(wait_until([&] { return m.sections() == Texts{"Connect Google Drive"}; }));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: sign-ins that don't work out", "[gdrive][accounts]") {
    FakeMpvx m;
    m.start();
    m.will("ui.pick_file", std::format(R"({{"name":"client_secret.json","data":"{}"}})", client_file()));
    REQUIRE(m.run("import-client"));

    m.will_not("auth.open", ErrorCode::Cancelled);
    REQUIRE(m.run("sign-in").error().code == ErrorCode::Cancelled);
    m.will_sign_in("access_denied");
    REQUIRE(m.refused("sign-in").starts_with("Google refused the sign-in."));
    m.will_sign_in("admin_policy_enforced");
    REQUIRE(m.refused("sign-in").starts_with("Your organization blocks apps"));
    m.scope = "openid";
    m.will_sign_in();
    REQUIRE(m.refused("sign-in") == "mpvx needs at least read access to your Drive.");
    REQUIRE(m.google.count("POST", "/revoke") == 1);
    REQUIRE(m.password("refresh.me1") == "");
    REQUIRE(m.roots.empty());

    // Only reading was allowed: no folder is made, and nothing is saved there.
    m.scope = "https://www.googleapis.com/auth/drive.readonly";
    m.will_sign_in();
    REQUIRE(m.refused("sign-in") == "");
    REQUIRE(wait_until([&] { return m.row("Me").has_value(); }));
    REQUIRE(m.row("Me")->detail->contains("can't save to Drive"));
    REQUIRE(m.folders().empty());
    REQUIRE(m.refused("save-link").starts_with("Connect a Google account that can save to Drive first"));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: offline, signed out by Google, and back", "[gdrive][accounts]") {
    FakeMpvx m;
    m.start();
    m.connect();
    const auto state = [&] { return std::pair(m.state_of("me1"), m.root("gdrive://me1/root") ? m.root("gdrive://me1/root")->message.value_or("") : ""); };

    // It comes back by itself.
    m.stop();
    m.google.fail({.path_prefix = "/drive/v3/about", .status = 0, .count = 12});
    m.start();
    REQUIRE(wait_until([&] { return state() == std::pair<std::string, std::string>("offline", "You're offline."); }));
    REQUIRE(wait_until([&] { return m.state_of("me1") == "ready"; }));

    m.stop();
    m.google.fail_token("invalid_grant");
    m.start();
    REQUIRE(wait_until([&] { return state() == std::pair<std::string, std::string>("needs_sign_in", "Google asked mpvx to sign in again."); }));
    const auto action = *m.root("gdrive://me1/root")->action;
    REQUIRE(action.label == "Reconnect");
    REQUIRE(wait_until([&] { return m.row("Me")->state.value_or("").starts_with("Needs sign-in"); }));
    const auto open = m.try_call("source.open", R"({"uri":"gdrive://me1/file/abc"})");
    REQUIRE(open.error().user_message == "me@example.com needs to sign in again.");
    REQUIRE(open.error().action->command == "reconnect");

    m.will_sign_in();
    REQUIRE(m.refused(action.command, action.args->str) == "");
    REQUIRE(query_value(m.opened, "login_hint") == "me@example.com");
    REQUIRE(wait_until([&] { return m.state_of("me1") == "ready"; }));

    // A keyring that is locked, then open.
    m.stop();
    m.keyring_problem = ErrorCode::Unavailable;
    m.start();
    REQUIRE(wait_until([&] { return state() == std::pair<std::string, std::string>("needs_sign_in", "Your keyring is locked."); }));
    {
        std::lock_guard lock(m.mu);
        m.keyring_problem = {};
    }
    REQUIRE(m.refused("reconnect") == "");
    REQUIRE(wait_until([&] { return m.state_of("me1") == "ready"; }));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: two accounts, access to everything, and removing one", "[gdrive][accounts]") {
    FakeMpvx m;
    m.start();
    m.connect();
    REQUIRE(wait_until([&] { return m.folders().size() == 1; }));
    m.google.set_user("you2", "you@example.com", "You");
    m.will_sign_in();
    REQUIRE(m.refused("sign-in") == "");
    REQUIRE(wait_until([&] { return m.folders().size() == 2 && m.row("You").has_value(); }));
    REQUIRE(m.row("You")->state == "Connected");
    REQUIRE(m.refused("use-account", R"({"account":"you2"})") == "");
    REQUIRE(wait_until([&] { return m.row("You")->state == "Connected · default"; }));
    REQUIRE(m.row("Default folder for saved videos")->detail == "mpvx · you@example.com");

    m.will("ui.confirm", R"({"confirmed":false})");
    REQUIRE(m.refused("allow-anywhere", R"({"account":"you2"})") == "");
    REQUIRE(m.shown("auth.open").size() == 2);
    m.will("ui.confirm", R"({"confirmed":true})");
    m.scope = "https://www.googleapis.com/auth/drive";
    m.will_sign_in();
    REQUIRE(m.refused("allow-anywhere", R"({"account":"you2"})") == "");
    REQUIRE(wait_until([&] { return m.buttons("You") == Texts{"Remove…"}; }));

    m.will("ui.confirm", R"({"confirmed":false})");
    REQUIRE(m.refused("remove-account", R"({"account":"you2"})") == "");
    REQUIRE(m.password("refresh.you2") == "rt-1");
    m.will("ui.confirm", R"({"confirmed":true})");
    REQUIRE(m.refused("remove-account", R"({"account":"you2"})") == "");
    REQUIRE(m.password("refresh.you2") == "");
    REQUIRE(m.google.count("POST", "/revoke") == 1);
    REQUIRE(m.folders().size() == 1);
    REQUIRE(m.folders()[0].starts_with("gdrive://me1/"));
    REQUIRE(m.state_of("you2") == "");
    REQUIRE(wait_until([&] { return m.row("Default folder for saved videos")->detail == "Not set"; }));
    REQUIRE_FALSE(m.row("You"));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: another window changes the accounts", "[gdrive][accounts]") {
    FakeMpvx m;
    m.start();
    m.connect();
    REQUIRE(wait_until([&] { return m.folders().size() == 1; }));
    const auto file = m.tmp.path / "state/cloud-accounts.json";
    // What the plugin of the other window does: it reads the file, changes it and writes it.
    const auto elsewhere = [&](const std::function<void(cloud::Registry&)>& edit) {
        std::mutex mu;
        cloud::Registry r = cloud::load_registry(file);
        (void)cloud::RegistryFile(file).change(mu, r, edit);
    };
    m.google.set_user("you2", "you@example.com", "You");
    REQUIRE(m.password("refresh.me1") == "rt-1");
    {
        std::lock_guard lock(m.mu);
        m.secrets["refresh.you2"] = "rt-1";
    }
    elsewhere([](cloud::Registry& r) {
        cloud::Account a = r.accounts.at(0);
        a.id = "you2";
        a.email = "you@example.com";
        a.display_name = "You";
        a.mpvx_folder_id.clear();
        a.library_setup_done = false;
        r.accounts.push_back(a);
    });
    REQUIRE(wait_until([&] { return m.row("You") && m.row("You")->state == "Connected"; }));
    REQUIRE(m.folders().size() == 1);  // the other window offers its folder

    // Both stay, whichever window saves something.
    REQUIRE(m.refused("use-account", R"({"account":"you2"})") == "");
    REQUIRE(cloud::load_registry(file).accounts.size() == 2);
    REQUIRE(cloud::load_registry(file).default_target->account == "you2");

    elsewhere([](cloud::Registry& r) { std::erase_if(r.accounts, [](const cloud::Account& a) { return a.id == "you2"; }); });
    REQUIRE(wait_until([&] { return !m.row("You"); }));
    REQUIRE(m.refused("use-account", R"({"account":"me1"})") == "");
    REQUIRE(cloud::load_registry(file).accounts.size() == 1);
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: the page never has more than mpvx shows", "[gdrive][accounts]") {
    gdrive::PageState s;
    for (int i = 0; i < 300; ++i) {
        cloud::Account a;
        a.id = std::to_string(i);
        a.email = "a@example.com";
        s.accounts.push_back(std::move(a));
        s.clients.push_back({std::to_string(i), "id", "Client"});
    }
    s.target = cloud::SaveTarget{"5", "", ""};
    s.tools.known = true;
    const auto p = gdrive::make_page(s);
    std::size_t rows = 0;
    for (const auto& section : p.sections) {
        rows += section.rows.size();
        for (const auto& r : section.rows) REQUIRE((!r.actions || r.actions->size() <= 8));
    }
    REQUIRE(rows <= 500);
    REQUIRE(p.sections.size() <= 32);
}
