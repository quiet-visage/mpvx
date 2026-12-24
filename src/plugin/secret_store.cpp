#include "plugin/secret_store.hpp"

#include "fs_util.hpp"
#include "sdk/json.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#if MPVX_HAVE_SDBUS
#include <systemd/sd-bus.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
#include <utility>

namespace mpvx::plugin {

using sdk::ErrorCode;
using sdk::fail;
namespace json = sdk::json;
template <typename T>
using Got = sdk::Result<T>;  // this file is also used without plugins, and has the SDK's errors

namespace secrets_wire {
struct SecretItem {
    std::string kind;
    std::string key;
    std::string secret;
};
struct SecretsFile {
    int64_t version{1};
    std::vector<SecretItem> items;
};
} // namespace secrets_wire

namespace {

constexpr std::size_t kMaxFile = 64u << 20;

[[nodiscard]] std::vector<std::string> sorted(std::vector<std::string> keys) {
    std::ranges::sort(keys);
    const auto same = std::ranges::unique(keys);
    keys.erase(same.begin(), same.end());
    return keys;
}

// Keeps other mpvx windows from changing the file meanwhile. Locks its folder, so that nothing is
// left behind; gives up after 2 seconds, because a network drive may never give the lock.
class FolderLock {
public:
    explicit FolderLock(const std::filesystem::path& folder) : fd_(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
        for (int i = 0; fd_ >= 0 && i < 100 && ::flock(fd_, LOCK_EX | LOCK_NB) != 0; ++i) ::usleep(20'000);
    }
    ~FolderLock() {
        if (fd_ >= 0) ::close(fd_);
    }
    FolderLock(const FolderLock&) = delete;
    FolderLock& operator=(const FolderLock&) = delete;

private:
    int fd_;
};

} // namespace

// --- FileSecretStore -------------------------------------------------------------------------

Got<std::vector<SecretStore::Item>> FileSecretStore::load() {
    const int fd = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) return std::vector<Item>{};
        return fail(ErrorCode::Invalid, std::format("Cannot read {}: {}", path_.string(), std::strerror(errno)));
    }
    struct stat st{};
    ::fstat(fd, &st);
    if ((st.st_mode & 077) != 0) ::fchmod(fd, 0600);  // tighten a copied or restored file
    std::string data;
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0 && data.size() <= kMaxFile) data.append(buf, static_cast<std::size_t>(n));
    ::close(fd);
    // Never a part of it: change() would write only that part back.
    if (n != 0) return fail(ErrorCode::Invalid, std::format("Cannot read {}", path_.string()));
    auto parsed = json::read<secrets_wire::SecretsFile>(data);
    if (!parsed) return std::unexpected(parsed.error());
    std::vector<Item> out;
    for (auto& it : parsed->items) out.push_back({std::move(it.kind), std::move(it.key), std::move(it.secret)});
    return out;
}

Got<void> FileSecretStore::change(const std::function<bool(std::vector<Item>&)>& edit) {
    std::lock_guard lock(mu_);
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    const FolderLock others(path_.parent_path());
    auto items = load();
    if (!items) return std::unexpected(items.error());
    if (!edit(*items)) return {};
    secrets_wire::SecretsFile f;
    for (Item& it : *items) f.items.push_back({std::move(it.kind), std::move(it.key), std::move(it.secret)});
    if (!write_private_file_atomic(path_, json::write(f))) return fail(ErrorCode::Invalid, std::format("Cannot write {}", path_.string()));
    return {};
}

Got<std::string> FileSecretStore::get(std::string_view kind, std::string_view key) {
    std::lock_guard lock(mu_);
    auto items = load();
    if (!items) return std::unexpected(items.error());
    for (const Item& it : *items) {
        if (it.kind == kind && it.key == key) return it.secret;
    }
    return fail(ErrorCode::NotFound, "No stored secret.");
}

Got<void> FileSecretStore::put(std::string_view kind, std::string_view key, std::string_view secret, std::string_view) {
    return change([&](std::vector<Item>& items) {
        std::erase_if(items, [&](const Item& it) { return it.kind == kind && it.key == key; });
        items.push_back({std::string(kind), std::string(key), std::string(secret)});
        return true;
    });
}

Got<void> FileSecretStore::erase(std::string_view kind, std::string_view key) {
    return change([&](std::vector<Item>& items) { return std::erase_if(items, [&](const Item& it) { return it.kind == kind && it.key == key; }) > 0; });
}

Got<std::vector<std::string>> FileSecretStore::keys(std::string_view kind) {
    std::lock_guard lock(mu_);
    auto items = load();
    if (!items) return std::unexpected(items.error());
    std::vector<std::string> out;
    for (Item& it : *items) {
        if (it.kind == kind) out.push_back(std::move(it.key));
    }
    return sorted(std::move(out));
}

Got<std::vector<SecretStore::Item>> FileSecretStore::list() {
    std::lock_guard lock(mu_);
    return load();
}

// --- DbusSecretStore -------------------------------------------------------------------------

DbusSecretStore::DbusSecretStore(BusFactory factory) : factory_(std::move(factory)) {}

#if MPVX_HAVE_SDBUS

namespace {

constexpr const char* kSvc = "org.freedesktop.secrets";
constexpr const char* kSvcPath = "/org/freedesktop/secrets";
constexpr const char* kSvcIface = "org.freedesktop.Secret.Service";
constexpr const char* kItemIface = "org.freedesktop.Secret.Item";
constexpr const char* kCollIface = "org.freedesktop.Secret.Collection";
constexpr const char* kPromptIface = "org.freedesktop.Secret.Prompt";

struct BusRef {
    sd_bus* b{nullptr};
    ~BusRef() {
        if (b) sd_bus_flush_close_unref(b);
    }
};
struct Msg {
    sd_bus_message* m{nullptr};
    ~Msg() {
        if (m) sd_bus_message_unref(m);
    }
};
struct BusErr {
    sd_bus_error e = SD_BUS_ERROR_NULL;
    ~BusErr() { sd_bus_error_free(&e); }
};

sdk::Error bus_error(std::string_view what, int r, const sd_bus_error* e) {
    if (r == -ECANCELED) return {ErrorCode::Cancelled, "mpvx is closing."};
    return {ErrorCode::Unsupported,
                 std::format("Keyring: {} failed ({})", what, e && e->message ? e->message : std::strerror(-r)), 0,
                 e && e->name ? e->name : ""};
}

using Cancelled = std::function<bool()>;

struct Answer {
    sd_bus_message** out;
    sd_bus_error* error;
    int result{0};
    bool done{false};
};
int on_answer(sd_bus_message* m, void* user, sd_bus_error*) {
    auto* const a = static_cast<Answer*>(user);
    a->done = true;
    if (const sd_bus_error* const e = sd_bus_message_get_error(m)) {
        a->result = -sd_bus_message_get_errno(m);
        (void)sd_bus_error_copy(a->error, e);
    } else if (a->out) {
        *a->out = sd_bus_message_ref(m);
    }
    return 0;
}
// Like sd_bus_call(), but it can be cancelled: a keyring may show its password dialog and answer
// only when that is closed.
int call(sd_bus* bus, sd_bus_message* m, sd_bus_error* error, sd_bus_message** out, const Cancelled& cancelled) {
    Answer a{out, error};
    sd_bus_slot* slot = nullptr;
    int r = sd_bus_call_async(bus, &slot, m, &on_answer, &a, 0);
    while (r >= 0 && !a.done) {
        if (cancelled && cancelled()) {
            r = -ECANCELED;
            break;
        }
        r = sd_bus_process(bus, nullptr);
        if (r == 0) r = sd_bus_wait(bus, 50'000);
        if (r == -EINTR) r = 0;
    }
    sd_bus_slot_unref(slot);
    return a.done ? a.result : r;
}
// A method whose arguments are strings and object paths.
template <class... Args>
int call(sd_bus* bus, const char* path, const char* interface, const char* method, sd_bus_error* error, sd_bus_message** out, const Cancelled& cancelled, const char* types,
         Args... args) {
    Msg m;
    int r = sd_bus_message_new_method_call(bus, &m.m, kSvc, path, interface, method);
    if (r >= 0 && *types) r = sd_bus_message_append(m.m, types, args...);
    return r < 0 ? r : call(bus, m.m, error, out, cancelled);
}

Got<std::vector<std::string>> read_paths(sd_bus_message* m) {
    std::vector<std::string> out;
    int r = sd_bus_message_enter_container(m, 'a', "o");
    if (r < 0) return std::unexpected(bus_error("read", r, nullptr));
    const char* p = nullptr;
    while ((r = sd_bus_message_read(m, "o", &p)) > 0) out.emplace_back(p);
    if (r < 0) return std::unexpected(bus_error("read", r, nullptr));
    sd_bus_message_exit_container(m);
    return out;
}

Got<std::string> open_session(sd_bus* bus, const Cancelled& cancelled) {
    BusErr err;
    Msg reply;
    const int r = call(bus, kSvcPath, kSvcIface, "OpenSession", &err.e, &reply.m, cancelled, "sv", "plain", "s", "");
    if (r < 0) return std::unexpected(bus_error("OpenSession", r, &err.e));
    sd_bus_message_skip(reply.m, "v");
    const char* path = nullptr;
    if (sd_bus_message_read(reply.m, "o", &path) < 0 || !path) return std::unexpected(bus_error("OpenSession", -EBADMSG, nullptr));
    return std::string(path);
}

struct PromptWait {
    bool done{false};
    bool dismissed{false};
};

int on_completed(sd_bus_message* m, void* user, sd_bus_error*) {
    auto* w = static_cast<PromptWait*>(user);
    int dismissed = 0;
    sd_bus_message_read(m, "b", &dismissed);
    w->dismissed = dismissed != 0;
    w->done = true;
    return 0;
}

// Runs a Secret Service prompt (keyring unlock) and waits for Completed (§4.6: 2 minutes).
Got<void> run_prompt(sd_bus* bus, const std::string& prompt, int timeout_s, const std::function<void(bool)>& notify, const Cancelled& cancelled) {
    if (prompt.empty() || prompt == "/") return {};
    PromptWait wait;
    sd_bus_slot* slot = nullptr;
    int r = sd_bus_match_signal(bus, &slot, nullptr, prompt.c_str(), kPromptIface, "Completed", &on_completed, &wait);
    if (r < 0) return std::unexpected(bus_error("Prompt", r, nullptr));
    BusErr err;
    r = call(bus, prompt.c_str(), kPromptIface, "Prompt", &err.e, nullptr, cancelled, "s", "");
    if (r < 0) {
        sd_bus_slot_unref(slot);
        return std::unexpected(bus_error("Prompt", r, &err.e));
    }
    if (notify) notify(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
    bool stop = false;
    while (!wait.done && !stop && std::chrono::steady_clock::now() < deadline) {
        r = sd_bus_process(bus, nullptr);
        if (r < 0) break;
        if (r == 0) sd_bus_wait(bus, 50'000);
        stop = cancelled && cancelled();
    }
    if (stop && !wait.done) {
        (void)sd_bus_call_method_async(bus, nullptr, kSvc, prompt.c_str(), kPromptIface, "Dismiss", nullptr, nullptr, "");
    }
    sd_bus_slot_unref(slot);
    if (notify) notify(false);
    if (!wait.done) return fail(stop ? ErrorCode::Cancelled : ErrorCode::Timeout, "The keyring stayed locked.");
    if (wait.dismissed) return fail(ErrorCode::Cancelled, "The keyring stayed locked.");
    return {};
}

Got<void> unlock(sd_bus* bus, const std::vector<std::string>& paths, int timeout_s, const std::function<void(bool)>& notify, const Cancelled& cancelled) {
    if (paths.empty()) return {};
    Msg m;
    int r = sd_bus_message_new_method_call(bus, &m.m, kSvc, kSvcPath, kSvcIface, "Unlock");
    if (r < 0) return std::unexpected(bus_error("Unlock", r, nullptr));
    sd_bus_message_open_container(m.m, 'a', "o");
    for (const auto& p : paths) sd_bus_message_append(m.m, "o", p.c_str());
    sd_bus_message_close_container(m.m);
    BusErr err;
    Msg reply;
    r = call(bus, m.m, &err.e, &reply.m, cancelled);
    if (r < 0) return std::unexpected(bus_error("Unlock", r, &err.e));
    (void)read_paths(reply.m);
    const char* prompt = nullptr;
    sd_bus_message_read(reply.m, "o", &prompt);
    return run_prompt(bus, prompt ? prompt : "/", timeout_s, notify, cancelled);
}

void append_attrs(sd_bus_message* m, std::string_view kind, std::string_view key) {
    sd_bus_message_open_container(m, 'a', "{ss}");
    sd_bus_message_append(m, "{ss}", "application", "mpvx");
    if (!kind.empty()) sd_bus_message_append(m, "{ss}", "kind", std::string(kind).c_str());
    if (!key.empty()) sd_bus_message_append(m, "{ss}", "key", std::string(key).c_str());
    sd_bus_message_close_container(m);
}

// Unlocked + locked item paths matching the attributes.
Got<std::pair<std::vector<std::string>, std::vector<std::string>>> find_items(sd_bus* bus, std::string_view kind,
                                                                            std::string_view key, const Cancelled& cancelled) {
    Msg m;
    int r = sd_bus_message_new_method_call(bus, &m.m, kSvc, kSvcPath, kSvcIface, "SearchItems");
    if (r < 0) return std::unexpected(bus_error("SearchItems", r, nullptr));
    append_attrs(m.m, kind, key);
    BusErr err;
    Msg reply;
    r = call(bus, m.m, &err.e, &reply.m, cancelled);
    if (r < 0) return std::unexpected(bus_error("SearchItems", r, &err.e));
    auto unlocked = read_paths(reply.m);
    if (!unlocked) return std::unexpected(unlocked.error());
    auto locked = read_paths(reply.m);
    if (!locked) return std::unexpected(locked.error());
    return std::pair{std::move(*unlocked), std::move(*locked)};
}

Got<std::string> get_secret(sd_bus* bus, const std::string& session, const std::string& item, const Cancelled& cancelled) {
    BusErr err;
    Msg reply;
    int r = call(bus, item.c_str(), kItemIface, "GetSecret", &err.e, &reply.m, cancelled, "o", session.c_str());
    if (r < 0) return std::unexpected(bus_error("GetSecret", r, &err.e));
    r = sd_bus_message_enter_container(reply.m, 'r', "oayays");
    if (r < 0) return std::unexpected(bus_error("GetSecret", r, nullptr));
    const char* sess = nullptr;
    sd_bus_message_read(reply.m, "o", &sess);
    const void* params = nullptr;
    std::size_t params_len = 0;
    sd_bus_message_read_array(reply.m, 'y', &params, &params_len);
    const void* value = nullptr;
    std::size_t value_len = 0;
    r = sd_bus_message_read_array(reply.m, 'y', &value, &value_len);
    if (r < 0) return std::unexpected(bus_error("GetSecret", r, nullptr));
    return std::string(static_cast<const char*>(value), value_len);
}

Got<std::map<std::string, std::string>> get_attrs(sd_bus* bus, const std::string& item, const Cancelled& cancelled) {
    BusErr err;
    Msg reply;
    int r = call(bus, item.c_str(), "org.freedesktop.DBus.Properties", "Get", &err.e, &reply.m, cancelled, "ss", kItemIface, "Attributes");
    if (r >= 0) r = sd_bus_message_enter_container(reply.m, 'v', "a{ss}");
    if (r < 0) return std::unexpected(bus_error("Attributes", r, &err.e));
    std::map<std::string, std::string> out;
    r = sd_bus_message_enter_container(reply.m, 'a', "{ss}");
    if (r < 0) return std::unexpected(bus_error("Attributes", r, nullptr));
    const char* k = nullptr;
    const char* v = nullptr;
    while (sd_bus_message_read(reply.m, "{ss}", &k, &v) > 0) out[k] = v;
    return out;
}

} // namespace

#define MPVX_OPEN_BUS(bus)                                                                                 \
    BusRef bus{factory_ ? factory_() : nullptr};                                                          \
    if (!factory_ && sd_bus_open_user(&bus.b) < 0) bus.b = nullptr;                                        \
    if (!bus.b) return fail(ErrorCode::Unsupported, "The system keyring is not available.")

Got<std::string> DbusSecretStore::get(std::string_view kind, std::string_view key) {
    MPVX_OPEN_BUS(bus);
    auto found = find_items(bus.b, kind, key, cancelled);
    if (!found) return std::unexpected(found.error());
    auto [unlocked, locked] = std::move(*found);
    if (unlocked.empty() && locked.empty()) return fail(ErrorCode::NotFound, "No stored secret.");
    if (unlocked.empty()) {
        if (auto u = unlock(bus.b, locked, prompt_timeout_s, on_unlock_prompt, cancelled); !u) return std::unexpected(u.error());
        unlocked = locked;
    }
    auto session = open_session(bus.b, cancelled);
    if (!session) return std::unexpected(session.error());
    return get_secret(bus.b, *session, unlocked.front(), cancelled);
}

Got<void> DbusSecretStore::put(std::string_view kind, std::string_view key, std::string_view secret,
                                  std::string_view label) {
    MPVX_OPEN_BUS(bus);
    BusErr err;
    Msg alias;
    int r = call(bus.b, kSvcPath, kSvcIface, "ReadAlias", &err.e, &alias.m, cancelled, "s", "default");
    if (r < 0) return std::unexpected(bus_error("ReadAlias", r, &err.e));
    const char* coll_c = nullptr;
    sd_bus_message_read(alias.m, "o", &coll_c);
    const std::string coll = coll_c ? coll_c : "/";
    if (coll == "/") return fail(ErrorCode::Unsupported, "The system keyring has no default collection.");
    if (auto u = unlock(bus.b, {coll}, prompt_timeout_s, on_unlock_prompt, cancelled); !u) return std::unexpected(u.error());
    auto session = open_session(bus.b, cancelled);
    if (!session) return std::unexpected(session.error());

    Msg m;
    r = sd_bus_message_new_method_call(bus.b, &m.m, kSvc, coll.c_str(), kCollIface, "CreateItem");
    if (r < 0) return std::unexpected(bus_error("CreateItem", r, nullptr));
    sd_bus_message_open_container(m.m, 'a', "{sv}");
    sd_bus_message_open_container(m.m, 'e', "sv");
    sd_bus_message_append(m.m, "s", "org.freedesktop.Secret.Item.Label");
    sd_bus_message_append(m.m, "v", "s", std::string(label).c_str());
    sd_bus_message_close_container(m.m);
    sd_bus_message_open_container(m.m, 'e', "sv");
    sd_bus_message_append(m.m, "s", "org.freedesktop.Secret.Item.Attributes");
    sd_bus_message_open_container(m.m, 'v', "a{ss}");
    append_attrs(m.m, kind, key);
    sd_bus_message_close_container(m.m);
    sd_bus_message_close_container(m.m);
    sd_bus_message_close_container(m.m);
    sd_bus_message_open_container(m.m, 'r', "oayays");
    sd_bus_message_append(m.m, "o", session->c_str());
    sd_bus_message_append_array(m.m, 'y', "", 0);
    sd_bus_message_append_array(m.m, 'y', secret.data(), secret.size());
    sd_bus_message_append(m.m, "s", "text/plain");
    sd_bus_message_close_container(m.m);
    sd_bus_message_append(m.m, "b", 1);
    BusErr cerr;
    Msg reply;
    r = call(bus.b, m.m, &cerr.e, &reply.m, cancelled);
    if (r < 0) return std::unexpected(bus_error("CreateItem", r, &cerr.e));
    const char* item = nullptr;
    const char* prompt = nullptr;
    sd_bus_message_read(reply.m, "oo", &item, &prompt);
    return run_prompt(bus.b, prompt ? prompt : "/", prompt_timeout_s, on_unlock_prompt, cancelled);
}

Got<void> DbusSecretStore::erase(std::string_view kind, std::string_view key) {
    MPVX_OPEN_BUS(bus);
    auto found = find_items(bus.b, kind, key, cancelled);
    if (!found) return std::unexpected(found.error());
    auto [unlocked, locked] = std::move(*found);
    if (!locked.empty()) {
        if (auto u = unlock(bus.b, locked, prompt_timeout_s, on_unlock_prompt, cancelled); !u) return std::unexpected(u.error());
        unlocked.insert(unlocked.end(), locked.begin(), locked.end());
    }
    for (const std::string& item : unlocked) {
        BusErr err;
        Msg reply;
        const int r = call(bus.b, item.c_str(), kItemIface, "Delete", &err.e, &reply.m, cancelled, "");
        if (r < 0) return std::unexpected(bus_error("Delete", r, &err.e));
        const char* prompt = nullptr;
        sd_bus_message_read(reply.m, "o", &prompt);
        if (auto p = run_prompt(bus.b, prompt ? prompt : "/", prompt_timeout_s, on_unlock_prompt, cancelled); !p) return std::unexpected(p.error());
    }
    return {};
}

Got<std::vector<std::string>> DbusSecretStore::keys(std::string_view kind) {
    MPVX_OPEN_BUS(bus);
    auto found = find_items(bus.b, kind, {}, cancelled);
    if (!found) return std::unexpected(found.error());
    const auto [unlocked, locked] = std::move(*found);
    std::vector<std::string> out;
    // False: an item doesn't say which key it is for.
    const auto read = [&](const std::vector<std::string>& items) -> Got<bool> {
        bool all = true;
        for (const std::string& item : items) {
            const auto attrs = get_attrs(bus.b, item, cancelled);
            if (!attrs) return std::unexpected(attrs.error());
            const auto name = attrs->find("key");
            if (name == attrs->end()) all = false;
            else out.push_back(name->second);
        }
        return all;
    };
    auto known = read(unlocked);
    if (known) known = read(locked);
    if (known && !*known && !locked.empty()) {
        // GNOME's keyring finds items that are locked, but shows what they are for only when it is open.
        if (auto u = unlock(bus.b, locked, prompt_timeout_s, on_unlock_prompt, cancelled); !u) return std::unexpected(u.error());
        known = read(locked);
    }
    if (!known) return std::unexpected(known.error());
    return sorted(std::move(out));
}

Got<std::vector<SecretStore::Item>> DbusSecretStore::list() {
    MPVX_OPEN_BUS(bus);
    auto found = find_items(bus.b, {}, {}, cancelled);
    if (!found) return std::unexpected(found.error());
    auto [unlocked, locked] = std::move(*found);
    if (!locked.empty()) {
        if (auto u = unlock(bus.b, locked, prompt_timeout_s, on_unlock_prompt, cancelled); !u) return std::unexpected(u.error());
        unlocked.insert(unlocked.end(), locked.begin(), locked.end());
    }
    auto session = open_session(bus.b, cancelled);
    if (!session) return std::unexpected(session.error());
    std::vector<Item> out;
    for (const std::string& item : unlocked) {
        auto attrs = get_attrs(bus.b, item, cancelled);
        auto secret = get_secret(bus.b, *session, item, cancelled);
        if (!attrs || !secret) continue;
        out.push_back({(*attrs)["kind"], (*attrs)["key"], std::move(*secret)});
    }
    return out;
}

bool secret_service_available() {
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) return false;
    BusErr err;
    Msg reply;
    int owned = 0;
    if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                           &err.e, &reply.m, "s", kSvc) >= 0) {
        sd_bus_message_read(reply.m, "b", &owned);
    }
    bool available = owned != 0;
    if (!available) {
        BusErr err2;
        Msg names;
        if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                               "ListActivatableNames", &err2.e, &names.m, "") >= 0 &&
            sd_bus_message_enter_container(names.m, 'a', "s") > 0) {
            const char* n = nullptr;
            while (sd_bus_message_read(names.m, "s", &n) > 0) {
                if (std::string_view(n) == kSvc) available = true;
            }
        }
    }
    sd_bus_flush_close_unref(bus);
    return available;
}

#else  // !MPVX_HAVE_SDBUS

Got<std::string> DbusSecretStore::get(std::string_view, std::string_view) {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
Got<void> DbusSecretStore::put(std::string_view, std::string_view, std::string_view, std::string_view) {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
Got<void> DbusSecretStore::erase(std::string_view, std::string_view) {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
Got<std::vector<std::string>> DbusSecretStore::keys(std::string_view) {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
Got<std::vector<SecretStore::Item>> DbusSecretStore::list() {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
bool secret_service_available() { return false; }

#endif

OpenedSecretStore open_secret_store(const std::filesystem::path& file, bool force_file) {
    if (force_file || !secret_service_available()) return {std::make_shared<FileSecretStore>(file), nullptr};
    const auto keyring = std::make_shared<DbusSecretStore>();
    return {keyring, keyring};
}

void move_secrets(const std::filesystem::path& file, SecretStore& keyring, const std::function<std::string(const SecretStore::Item&)>& label) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return;
    const auto items = FileSecretStore(file).list();
    if (!items) return;
    for (const auto& it : *items) {
        if (!keyring.put(it.kind, it.key, it.secret, label(it))) return;  // the next would ask again to unlock it
    }
    std::filesystem::remove(file, ec);
}

} // namespace mpvx::plugin
