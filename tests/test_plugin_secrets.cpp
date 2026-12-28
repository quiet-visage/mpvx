// The passwords of plugins (docs/plugin-system-spec.md §10.1, E-63, E-64).
#include "plugin/secrets.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace mpvx::plugin;
namespace sdk = mpvx::sdk;
namespace fs = std::filesystem;

namespace {

// A keyring that can be locked.
struct FakeKeyring final : SecretStore {
    std::map<std::pair<std::string, std::string>, std::string> items;
    std::vector<std::string> labels;
    std::atomic<bool> locked{false};
    int puts_left{1000};

    [[nodiscard]] static std::unexpected<sdk::Error> closed() { return sdk::fail(sdk::ErrorCode::Timeout, "The keyring stayed locked."); }
    sdk::Result<std::string> get(std::string_view kind, std::string_view key) override {
        const auto it = items.find({std::string(kind), std::string(key)});
        if (it == items.end()) return sdk::fail(sdk::ErrorCode::NotFound, "none");
        if (locked) return closed();
        return it->second;
    }
    sdk::Result<void> put(std::string_view kind, std::string_view key, std::string_view secret, std::string_view label) override {
        if (locked || puts_left-- <= 0) return closed();
        items[{std::string(kind), std::string(key)}] = secret;
        labels.emplace_back(label);
        return {};
    }
    sdk::Result<void> erase(std::string_view kind, std::string_view key) override {
        if (locked) return closed();
        items.erase({std::string(kind), std::string(key)});
        return {};
    }
    sdk::Result<std::vector<std::string>> keys(std::string_view kind) override {
        std::vector<std::string> out;
        for (const auto& [id, secret] : items) {
            if (id.first == kind) out.push_back(id.second);
        }
        return out;
    }
    sdk::Result<std::vector<Item>> list() override { return std::vector<Item>{}; }
};

// The answers come on the worker here: `post` runs them at once.
struct World {
    mpvx::test::TempDir tmp{"plugin-secrets"};
    fs::path file = tmp.path / "secrets.json";
    std::shared_ptr<FakeKeyring> keyring;
    std::atomic<int> opened{0}, in_file{0};
    std::unique_ptr<Secrets> secrets;

    explicit World(bool with_keyring) {
        if (with_keyring) keyring = std::make_shared<FakeKeyring>();
        make();
    }
    void make() {
        secrets = std::make_unique<Secrets>(Secrets::Deps{
            .file = file,
            .open = [this]() -> OpenedSecretStore {
                ++opened;
                // Not a DbusSecretStore, so this world moves the file's entries itself.
                if (keyring) return {keyring, nullptr};
                return open_secret_store(file, true);
            },
            .post = [](const std::function<void()>& f) { f(); },
            .in_file = [this] { ++in_file; },
            .locked = [] {},
        });
    }
    Result<std::string> get(const std::string& plugin, std::string key) {
        std::promise<Result<std::string>> p;
        secrets->get(plugin, std::move(key), [&](Result<std::string> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    }
    Result<void> set(const std::string& plugin, std::string key, std::string value) {
        std::promise<Result<void>> p;
        secrets->set(plugin, "Foo", std::move(key), std::move(value), [&](Result<void> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    }
    Result<void> erase(const std::string& plugin, std::string key) {
        std::promise<Result<void>> p;
        secrets->erase(plugin, std::move(key), [&](Result<void> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    }
    std::vector<std::string> keys(const std::string& plugin) {
        std::promise<Result<std::vector<std::string>>> p;
        secrets->keys(plugin, [&](Result<std::vector<std::string>> r) { p.set_value(std::move(r)); });
        return p.get_future().get().value();
    }
    Result<void> forget(const std::string& plugin) {
        std::promise<Result<void>> p;
        secrets->forget(plugin, [&](Result<void> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    }
};

} // namespace

TEST_CASE("Secrets: each plugin has its own", "[plugin][secrets]") {
    World w(false);
    REQUIRE(w.opened == 0);  // not before a plugin asks
    REQUIRE(w.get("foo", "token").error().code == ErrorCode::NotFound);
    REQUIRE(w.set("foo", "token", "a"));
    REQUIRE(w.set("bar", "token", "b"));
    REQUIRE(w.set("foo", "plugin.bar", "c"));  // just a name (E-64)
    REQUIRE(w.get("foo", "token") == "a");
    REQUIRE(w.keys("foo") == std::vector<std::string>{"plugin.bar", "token"});
    REQUIRE(w.set("foo", "token", "a2"));
    REQUIRE(w.get("foo", "token") == "a2");
    REQUIRE(w.erase("foo", "token"));
    REQUIRE(w.erase("foo", "token"));  // again
    REQUIRE(w.get("foo", "token").error().code == ErrorCode::NotFound);
    REQUIRE(w.get("bar", "token") == "b");
    REQUIRE(w.forget("foo"));
    REQUIRE(w.keys("foo").empty());
    REQUIRE(w.get("bar", "token") == "b");
    REQUIRE(w.opened == 1);
    REQUIRE(w.in_file == 1);
}

TEST_CASE("Secrets: at most 64 entries", "[plugin][secrets]") {
    World w(false);
    for (int i = 0; i < 64; ++i) REQUIRE(w.set("foo", std::format("k{}", i), "x"));
    REQUIRE(w.set("foo", "one-more", "x").error().code == ErrorCode::NotNow);  // E-63
    REQUIRE(w.set("foo", "k0", "y"));  // it is there already
    REQUIRE(w.set("bar", "k", "x"));
}

TEST_CASE("Secrets: a locked keyring isn't an empty one", "[plugin][secrets]") {
    World w(true);
    REQUIRE(w.set("foo", "token", "a"));
    REQUIRE(w.keyring->labels == std::vector<std::string>{"mpvx: Foo (token)"});
    w.keyring->locked = true;
    const auto r = w.get("foo", "token");
    REQUIRE(r.error().code == ErrorCode::Unavailable);
    REQUIRE(r.error().user_message == "Unlock your keyring to continue.");
    REQUIRE(w.get("foo", "other").error().code == ErrorCode::NotFound);
    REQUIRE(w.set("foo", "token", "b").error().code == ErrorCode::Unavailable);
    REQUIRE(w.forget("foo").error().code == ErrorCode::Unavailable);
}

TEST_CASE("Secrets: a file that can't be read isn't an empty one", "[plugin][secrets]") {
    World w(false);
    std::ofstream(w.file) << "{ damaged";
    REQUIRE(w.get("foo", "token").error().code == ErrorCode::Unavailable);
    REQUIRE_FALSE(w.get("foo", "token").error().message.contains(w.tmp.path.string()));
    REQUIRE(w.set("foo", "token", "b").error().code == ErrorCode::Unavailable);
    REQUIRE(mpvx::test::read_text(w.file) == "{ damaged");
}

TEST_CASE("Secrets: moving from the file to a keyring", "[plugin][secrets]") {
    mpvx::test::TempDir tmp("move-secrets");
    const fs::path file = tmp.path / "s.json";
    FileSecretStore old(file);
    for (const char* key : {"a", "b", "c"}) REQUIRE(old.put("plugin:foo", key, key, ""));
    const auto label = [](const SecretStore::Item& it) { return it.key; };
    FakeKeyring keyring;
    keyring.puts_left = 1;  // it is locked in between
    move_secrets(file, keyring, label);
    REQUIRE(old.list()->size() == 3);  // nothing is lost
    keyring.puts_left = 1000;
    move_secrets(file, keyring, label);
    REQUIRE_FALSE(fs::exists(file));
    REQUIRE(keyring.keys("plugin:foo")->size() == 3);
    REQUIRE(keyring.get("plugin:foo", "c") == "c");
    move_secrets(file, keyring, label);  // nothing there
}

TEST_CASE("Secrets: names", "[plugin][secrets]") {
    for (const std::string_view good : {"a", "Token_1.x-y", "plugin.other"}) REQUIRE(is_secret_key(good));
    REQUIRE(is_secret_key(std::string(128, 'a')));
    for (const std::string_view bad : {"", "a/b", "a b", "a:b", "é", "a\n"}) REQUIRE_FALSE(is_secret_key(bad));
    REQUIRE_FALSE(is_secret_key(std::string(129, 'a')));
}

TEST_CASE("Secrets: a plugin takes over what mpvx saved itself", "[plugin][secrets][legacy]") {
    const std::vector<Secrets::Adopted> kinds{{"old-client", "client."}, {"old-refresh", "refresh."}};
    const auto adopt = [&](World& w, const fs::path& old) {
        std::promise<Result<void>> p;
        w.secrets->adopt("foo", "Foo", kinds, old, [&](Result<void> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    };
    World w(true);
    const fs::path old = w.tmp.path / "old.json";
    REQUIRE(FileSecretStore(old).put("old-client", "c.example.com", "secret", ""));
    w.keyring->items[{"old-refresh", "me"}] = "token";
    w.keyring->items[{"old-refresh", "you"}] = "stale";
    w.keyring->items[{"old-refresh", "not a key"}] = "x";
    w.keyring->items[{"other", "me"}] = "y";
    REQUIRE(w.set("foo", "refresh.you", "fresh"));

    w.keyring->locked = true;
    REQUIRE(adopt(w, old).error().user_message == "Unlock your keyring to continue.");
    w.keyring->locked = false;
    for (int i = 0; i < 2; ++i) {  // it can be repeated
        REQUIRE(adopt(w, old));
        REQUIRE(w.keys("foo") == std::vector<std::string>{"client.c.example.com", "refresh.me", "refresh.you"});
        REQUIRE(w.get("foo", "client.c.example.com") == "secret");
        REQUIRE(w.get("foo", "refresh.me") == "token");
        REQUIRE(w.get("foo", "refresh.you") == "fresh");
    }
    REQUIRE(w.keyring->items.contains({"old-refresh", "me"}));  // the originals stay
    REQUIRE(fs::exists(old));
    REQUIRE(adopt(w, w.tmp.path / "missing.json"));
}
