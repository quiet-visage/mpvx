// Where passwords are kept: the keyring, or a file (docs/plugin-system-spec.md §10.1).
#include "fs_util.hpp"
#include "plugin/secret_store.hpp"
#include "support/test_util.hpp"

#include <sys/socket.h>
#include <sys/stat.h>

#if MPVX_HAVE_SDBUS
#include <systemd/sd-bus.h>
#include <systemd/sd-id128.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <map>
#include <mutex>
#include <thread>

using namespace mpvx;
using namespace mpvx::plugin;
using mpvx::sdk::ErrorCode;

namespace {
// Two of the kinds that mpvx's own Google Drive used (src/plugin/legacy_drive.cpp).
constexpr std::string_view kSecretRefresh = "gdrive-refresh";
constexpr std::string_view kSecretClient = "gdrive-client-secret";
} // namespace

TEST_CASE("FileSecretStore: 0600, atomic replace, CRUD", "[plugin][secrets]") {
    test::TempDir tmp("secrets");
    const auto path = tmp.path / "state" / "cloud-secrets.json";
    FileSecretStore s(path);
    REQUIRE(s.get(kSecretRefresh, "acct").error().code == ErrorCode::NotFound);
    REQUIRE(s.put(kSecretRefresh, "acct", "rt-1", "label"));
    REQUIRE(s.put(kSecretClient, "cid", "sec", "label"));
    REQUIRE(s.get(kSecretRefresh, "acct") == "rt-1");
    struct stat st{};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0600);
    REQUIRE(s.put(kSecretRefresh, "acct", "rt-2", "label"));  // replace, not duplicate
    REQUIRE(s.get(kSecretRefresh, "acct") == "rt-2");
    REQUIRE(s.list()->size() == 2);
    REQUIRE(s.erase(kSecretRefresh, "acct"));
    REQUIRE(s.get(kSecretRefresh, "acct").error().code == ErrorCode::NotFound);
    REQUIRE(s.list()->size() == 1);
    // No temp files left behind.
    int files = 0;
    for ([[maybe_unused]] const auto& e : std::filesystem::directory_iterator(path.parent_path())) ++files;
    REQUIRE(files == 1);
    // A copied file with loose permissions is tightened on read.
    ::chmod(path.c_str(), 0644);
    REQUIRE(s.get(kSecretClient, "cid") == "sec");
    REQUIRE(::stat(path.c_str(), &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0600);
}

TEST_CASE("FileSecretStore: two stores on one file, large entries, and a damaged file", "[plugin][secrets]") {
    test::TempDir tmp("secrets-shared");
    const auto path = tmp.path / "s.json";
    FileSecretStore a(path), b(path);  // as in two windows
    {
        const auto fill = [](FileSecretStore& s, const std::string& kind) {
            for (int i = 0; i < 30; ++i) (void)s.put(kind, std::to_string(i), "x", "");
        };
        std::jthread one(fill, std::ref(a), "one"), two(fill, std::ref(b), "two");
    }
    REQUIRE(a.keys("one")->size() == 30);
    REQUIRE(a.keys("two")->size() == 30);
    REQUIRE(a.keys("three")->empty());

    const std::string large(16u << 10, '\x01');  // 6 bytes each in JSON
    for (int i = 0; i < 64; ++i) REQUIRE(a.put("large", std::to_string(i), large, ""));
    REQUIRE(b.get("large", "63") == large);
    REQUIRE(b.get("one", "0") == "x");

    std::ofstream(path) << "{\"version\":1,\"items\":[{";
    REQUIRE(a.get("one", "0").error().code != ErrorCode::NotFound);
    REQUIRE_FALSE(a.put("one", "0", "y", ""));  // it doesn't replace what it can't read
    REQUIRE(test::read_text(path).ends_with("[{"));
}

TEST_CASE("write_private_file_atomic creates 0600 files", "[plugin][secrets]") {
    test::TempDir tmp("private");
    const auto p = tmp.path / "x.json";
    REQUIRE(write_private_file_atomic(p, "{}"));
    struct stat st{};
    REQUIRE(::stat(p.c_str(), &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0600);
    REQUIRE(write_private_file_atomic(p, "{\"a\":1}"));
}

#if MPVX_HAVE_SDBUS

namespace {

// Minimal org.freedesktop.Secret.Service over a peer-to-peer connection.
struct FakeSecretService {
    struct Item {
        std::map<std::string, std::string> attrs;
        std::string label;
        std::string secret;
    };
    std::mutex mu;
    std::map<std::string, Item> items;  // path → item
    int next{1};
    bool locked{false};
    bool hides{false};  // like GNOME's: a locked item doesn't show its attributes
    bool prompts{0};
    std::vector<std::jthread> threads;

    sd_bus* connect() {
        int fds[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) return nullptr;
        sd_bus* srv = nullptr;
        sd_bus_new(&srv);
        sd_bus_set_fd(srv, fds[0], fds[0]);
        sd_id128_t id;
        sd_id128_randomize(&id);
        sd_bus_set_server(srv, 1, id);
        sd_bus_set_anonymous(srv, 1);
        sd_bus_add_filter(srv, nullptr, &FakeSecretService::on_message, this);
        sd_bus_start(srv);
        threads.emplace_back([srv](std::stop_token st) {
            while (!st.stop_requested()) {
                const int r = sd_bus_process(srv, nullptr);
                if (r < 0) break;
                if (r == 0 && sd_bus_wait(srv, 50'000) < 0) break;
            }
            sd_bus_flush_close_unref(srv);
        });
        sd_bus* cli = nullptr;
        sd_bus_new(&cli);
        sd_bus_set_fd(cli, fds[1], fds[1]);
        sd_bus_set_anonymous(cli, 1);
        if (sd_bus_start(cli) < 0) {
            sd_bus_unref(cli);
            return nullptr;
        }
        return cli;
    }

    static std::map<std::string, std::string> read_attrs(sd_bus_message* m) {
        std::map<std::string, std::string> a;
        sd_bus_message_enter_container(m, 'a', "{ss}");
        const char* k = nullptr;
        const char* v = nullptr;
        while (sd_bus_message_read(m, "{ss}", &k, &v) > 0) a[k] = v;
        sd_bus_message_exit_container(m);
        return a;
    }

    std::vector<std::string> matching(const std::map<std::string, std::string>& q) {
        std::vector<std::string> out;
        for (const auto& [path, it] : items) {
            bool ok = true;
            for (const auto& [k, v] : q) {
                auto f = it.attrs.find(k);
                ok = ok && f != it.attrs.end() && f->second == v;
            }
            if (ok) out.push_back(path);
        }
        return out;
    }

    static int on_message(sd_bus_message* m, void* user, sd_bus_error*) {
        auto* self = static_cast<FakeSecretService*>(user);
        uint8_t type = 0;
        sd_bus_message_get_type(m, &type);
        if (type != SD_BUS_MESSAGE_METHOD_CALL) return 0;
        const std::string member = sd_bus_message_get_member(m);
        const std::string path = sd_bus_message_get_path(m);
        sd_bus* bus = sd_bus_message_get_bus(m);
        sd_bus_message* reply = nullptr;
        sd_bus_message_new_method_return(m, &reply);
        std::lock_guard lock(self->mu);
        if (member == "OpenSession") {
            sd_bus_message_append(reply, "vo", "s", "", "/org/freedesktop/secrets/session/1");
        } else if (member == "SearchItems") {
            const auto q = read_attrs(m);
            const auto found = self->matching(q);
            sd_bus_message_open_container(reply, 'a', "o");
            if (!self->locked) {
                for (const auto& p : found) sd_bus_message_append(reply, "o", p.c_str());
            }
            sd_bus_message_close_container(reply);
            sd_bus_message_open_container(reply, 'a', "o");
            if (self->locked) {
                for (const auto& p : found) sd_bus_message_append(reply, "o", p.c_str());
            }
            sd_bus_message_close_container(reply);
        } else if (member == "Unlock") {
            sd_bus_message_open_container(reply, 'a', "o");
            sd_bus_message_close_container(reply);
            sd_bus_message_append(reply, "o", self->locked ? "/org/freedesktop/secrets/prompt/1" : "/");
        } else if (member == "Prompt") {
            self->locked = false;
            self->prompts = true;
            sd_bus_send(bus, reply, nullptr);
            sd_bus_message_unref(reply);
            sd_bus_emit_signal(bus, path.c_str(), "org.freedesktop.Secret.Prompt", "Completed", "bv", 0, "ao", 0);
            return 1;
        } else if (member == "ReadAlias") {
            sd_bus_message_append(reply, "o", "/org/freedesktop/secrets/collection/login");
        } else if (member == "CreateItem") {
            Item it;
            sd_bus_message_enter_container(m, 'a', "{sv}");
            while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                const char* key = nullptr;
                sd_bus_message_read(m, "s", &key);
                if (std::string_view(key) == "org.freedesktop.Secret.Item.Attributes") {
                    sd_bus_message_enter_container(m, 'v', "a{ss}");
                    it.attrs = read_attrs(m);
                    sd_bus_message_exit_container(m);
                } else {
                    const char* label = nullptr;
                    sd_bus_message_read(m, "v", "s", &label);
                    it.label = label ? label : "";
                }
                sd_bus_message_exit_container(m);
            }
            sd_bus_message_exit_container(m);
            sd_bus_message_enter_container(m, 'r', "oayays");
            const char* sess = nullptr;
            sd_bus_message_read(m, "o", &sess);
            const void* p = nullptr;
            std::size_t n = 0;
            sd_bus_message_read_array(m, 'y', &p, &n);
            sd_bus_message_read_array(m, 'y', &p, &n);
            it.secret.assign(static_cast<const char*>(p), n);
            for (const auto& old : self->matching(it.attrs)) self->items.erase(old);  // replace=true
            const std::string ipath = std::format("/org/freedesktop/secrets/collection/login/{}", self->next++);
            self->items[ipath] = it;
            sd_bus_message_append(reply, "oo", ipath.c_str(), "/");
        } else if (member == "GetSecret") {
            auto f = self->items.find(path);
            sd_bus_message_open_container(reply, 'r', "oayays");
            sd_bus_message_append(reply, "o", "/org/freedesktop/secrets/session/1");
            sd_bus_message_append_array(reply, 'y', "", 0);
            const std::string sec = f != self->items.end() ? f->second.secret : "";
            sd_bus_message_append_array(reply, 'y', sec.data(), sec.size());
            sd_bus_message_append(reply, "s", "text/plain");
            sd_bus_message_close_container(reply);
        } else if (member == "Delete") {
            self->items.erase(path);
            sd_bus_message_append(reply, "o", "/");
        } else if (member == "Get") {
            auto f = self->items.find(path);
            sd_bus_message_open_container(reply, 'v', "a{ss}");
            sd_bus_message_open_container(reply, 'a', "{ss}");
            if (f != self->items.end() && !(self->locked && self->hides)) {
                for (const auto& [k, v] : f->second.attrs) sd_bus_message_append(reply, "{ss}", k.c_str(), v.c_str());
            }
            sd_bus_message_close_container(reply);
            sd_bus_message_close_container(reply);
        }
        sd_bus_send(bus, reply, nullptr);
        sd_bus_message_unref(reply);
        return 1;
    }
};

} // namespace

TEST_CASE("DbusSecretStore against a fake Secret Service", "[plugin][secrets]") {
    FakeSecretService fake;
    DbusSecretStore store([&] { return fake.connect(); });
    store.prompt_timeout_s = 5;

    REQUIRE(store.get(kSecretRefresh, "acct").error().code == ErrorCode::NotFound);
    REQUIRE(store.put(kSecretRefresh, "acct", "rt-secret", "mpvx: Google Drive (me@example.com)"));
    REQUIRE(store.get(kSecretRefresh, "acct") == "rt-secret");
    {
        std::lock_guard lock(fake.mu);
        REQUIRE(fake.items.size() == 1);
        const auto& it = fake.items.begin()->second;
        REQUIRE(it.attrs.at("application") == "mpvx");
        REQUIRE(it.attrs.at("kind") == "gdrive-refresh");
        REQUIRE(it.attrs.at("key") == "acct");
        REQUIRE(it.label == "mpvx: Google Drive (me@example.com)");
    }
    REQUIRE(store.put(kSecretRefresh, "acct", "rt-2", "label"));  // replace
    REQUIRE(store.get(kSecretRefresh, "acct") == "rt-2");
    REQUIRE(store.put(kSecretClient, "cid", "sec", "label"));
    auto all = store.list();
    REQUIRE(all);
    REQUIRE(all->size() == 2);

    // Locked collection: Unlock returns a prompt; the store waits for Completed.
    {
        std::lock_guard lock(fake.mu);
        fake.locked = true;
    }
    std::atomic<int> notified{0};
    store.on_unlock_prompt = [&](bool) { ++notified; };
    REQUIRE(store.get(kSecretClient, "cid") == "sec");
    REQUIRE(fake.prompts);
    REQUIRE(notified == 2);  // waiting, then done

    REQUIRE(store.keys(kSecretClient) == std::vector<std::string>{"cid"});
    REQUIRE(store.keys("other")->empty());
    for (const bool hides : {false, true}) {
        {
            std::lock_guard lock(fake.mu);
            fake.locked = true;
            fake.hides = hides;
            fake.prompts = false;
        }
        REQUIRE(store.keys(kSecretClient) == std::vector<std::string>{"cid"});
        REQUIRE(fake.prompts == hides);  // the user is only asked if there is no other way
    }

    REQUIRE(store.erase(kSecretRefresh, "acct"));
    REQUIRE(store.get(kSecretRefresh, "acct").error().code == ErrorCode::NotFound);
}

TEST_CASE("DbusSecretStore: a call that waits can be cancelled", "[plugin][secrets]") {
    // A keyring that never answers.
    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fds) == 0);
    sd_bus* silent = nullptr;
    sd_id128_t id{};
    REQUIRE(sd_id128_randomize(&id) >= 0);
    REQUIRE(sd_bus_new(&silent) >= 0);
    REQUIRE(sd_bus_set_fd(silent, fds[0], fds[0]) >= 0);
    REQUIRE(sd_bus_set_server(silent, 1, id) >= 0);
    REQUIRE(sd_bus_set_anonymous(silent, 1) >= 0);
    REQUIRE(sd_bus_add_filter(silent, nullptr, [](sd_bus_message*, void*, sd_bus_error*) { return 1; }, nullptr) >= 0);
    REQUIRE(sd_bus_start(silent) >= 0);
    std::atomic<bool> stop{false}, over{false};
    std::jthread server([&] {
        while (!over) {
            (void)sd_bus_process(silent, nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    DbusSecretStore store([&]() -> sd_bus* {
        sd_bus* cli = nullptr;
        if (sd_bus_new(&cli) < 0 || sd_bus_set_fd(cli, fds[1], fds[1]) < 0 || sd_bus_start(cli) < 0) return nullptr;
        return cli;
    });
    store.cancelled = [&] { return stop.load(); };
    std::jthread quit([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        stop = true;
    });
    const auto began = std::chrono::steady_clock::now();
    REQUIRE(store.get("kind", "key").error().code == ErrorCode::Cancelled);
    REQUIRE(std::chrono::steady_clock::now() - began < std::chrono::seconds(2));
    over = true;
    server.join();
    sd_bus_unref(silent);
}

#endif
