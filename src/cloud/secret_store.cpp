#include "cloud/secret_store.hpp"

#include "cloud/json.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if MPVX_HAVE_SDBUS
#include <systemd/sd-bus.h>
#endif

#include <cerrno>
#include <chrono>
#include <cstring>
#include <random>

namespace mpvx::cloud {

namespace wire {
struct SecretItem {
    std::string kind;
    std::string key;
    std::string secret;
};
struct SecretsFile {
    int64_t version{1};
    std::vector<SecretItem> items;
};
} // namespace wire

// --- Private atomic file --------------------------------------------------------------------

bool write_private_file_atomic(const std::filesystem::path& path, std::string_view data) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    thread_local std::mt19937_64 rng{std::random_device{}()};
    const std::filesystem::path tmp = path.string() + std::format(".tmp.{:x}", rng());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0 || ::close(fd) != 0 || ::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (const int dfd = ::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
    return true;
}

// --- FileSecretStore -------------------------------------------------------------------------

Result<std::vector<SecretStore::Item>> FileSecretStore::load_locked() {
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
    while ((n = ::read(fd, buf, sizeof(buf))) > 0 && data.size() < (1u << 20)) data.append(buf, static_cast<std::size_t>(n));
    ::close(fd);
    auto parsed = json::read<wire::SecretsFile>(data);
    if (!parsed) return std::unexpected(parsed.error());
    std::vector<Item> out;
    for (auto& it : parsed->items) out.push_back({std::move(it.kind), std::move(it.key), std::move(it.secret)});
    return out;
}

Result<void> FileSecretStore::save_locked(const std::vector<Item>& items) {
    wire::SecretsFile f;
    for (const Item& it : items) f.items.push_back({it.kind, it.key, it.secret});
    if (!write_private_file_atomic(path_, json::write(f))) {
        return fail(ErrorCode::Invalid, std::format("Cannot write {}", path_.string()));
    }
    return {};
}

Result<std::string> FileSecretStore::get(std::string_view kind, std::string_view key) {
    std::lock_guard lock(mu_);
    auto items = load_locked();
    if (!items) return std::unexpected(items.error());
    for (const Item& it : *items) {
        if (it.kind == kind && it.key == key) return it.secret;
    }
    return fail(ErrorCode::NotFound, "No stored secret.");
}

Result<void> FileSecretStore::put(std::string_view kind, std::string_view key, std::string_view secret, std::string_view) {
    std::lock_guard lock(mu_);
    auto items = load_locked();
    if (!items) return std::unexpected(items.error());
    std::erase_if(*items, [&](const Item& it) { return it.kind == kind && it.key == key; });
    items->push_back({std::string(kind), std::string(key), std::string(secret)});
    return save_locked(*items);
}

Result<void> FileSecretStore::erase(std::string_view kind, std::string_view key) {
    std::lock_guard lock(mu_);
    auto items = load_locked();
    if (!items) return std::unexpected(items.error());
    const auto n = std::erase_if(*items, [&](const Item& it) { return it.kind == kind && it.key == key; });
    if (n == 0) return {};
    return save_locked(*items);
}

Result<std::vector<SecretStore::Item>> FileSecretStore::list() {
    std::lock_guard lock(mu_);
    return load_locked();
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

Error bus_error(std::string_view what, int r, const sd_bus_error* e) {
    return Error{ErrorCode::Unsupported,
                 std::format("Keyring: {} failed ({})", what, e && e->message ? e->message : std::strerror(-r)), 0,
                 e && e->name ? e->name : ""};
}

Result<std::vector<std::string>> read_paths(sd_bus_message* m) {
    std::vector<std::string> out;
    int r = sd_bus_message_enter_container(m, 'a', "o");
    if (r < 0) return std::unexpected(bus_error("read", r, nullptr));
    const char* p = nullptr;
    while ((r = sd_bus_message_read(m, "o", &p)) > 0) out.emplace_back(p);
    if (r < 0) return std::unexpected(bus_error("read", r, nullptr));
    sd_bus_message_exit_container(m);
    return out;
}

Result<std::string> open_session(sd_bus* bus) {
    BusErr err;
    Msg reply;
    const int r = sd_bus_call_method(bus, kSvc, kSvcPath, kSvcIface, "OpenSession", &err.e, &reply.m, "sv", "plain", "s", "");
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
Result<void> run_prompt(sd_bus* bus, const std::string& prompt, int timeout_s, const std::function<void(bool)>& notify) {
    if (prompt.empty() || prompt == "/") return {};
    PromptWait wait;
    sd_bus_slot* slot = nullptr;
    int r = sd_bus_match_signal(bus, &slot, nullptr, prompt.c_str(), kPromptIface, "Completed", &on_completed, &wait);
    if (r < 0) return std::unexpected(bus_error("Prompt", r, nullptr));
    BusErr err;
    r = sd_bus_call_method(bus, kSvc, prompt.c_str(), kPromptIface, "Prompt", &err.e, nullptr, "s", "");
    if (r < 0) {
        sd_bus_slot_unref(slot);
        return std::unexpected(bus_error("Prompt", r, &err.e));
    }
    if (notify) notify(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
    while (!wait.done && std::chrono::steady_clock::now() < deadline) {
        r = sd_bus_process(bus, nullptr);
        if (r < 0) break;
        if (r == 0) sd_bus_wait(bus, 100'000);
    }
    sd_bus_slot_unref(slot);
    if (notify) notify(false);
    if (!wait.done) return fail(ErrorCode::Timeout, "The keyring stayed locked.");
    if (wait.dismissed) return fail(ErrorCode::Cancelled, "The keyring stayed locked.");
    return {};
}

Result<void> unlock(sd_bus* bus, const std::vector<std::string>& paths, int timeout_s, const std::function<void(bool)>& notify) {
    if (paths.empty()) return {};
    Msg call;
    int r = sd_bus_message_new_method_call(bus, &call.m, kSvc, kSvcPath, kSvcIface, "Unlock");
    if (r < 0) return std::unexpected(bus_error("Unlock", r, nullptr));
    sd_bus_message_open_container(call.m, 'a', "o");
    for (const auto& p : paths) sd_bus_message_append(call.m, "o", p.c_str());
    sd_bus_message_close_container(call.m);
    BusErr err;
    Msg reply;
    r = sd_bus_call(bus, call.m, 0, &err.e, &reply.m);
    if (r < 0) return std::unexpected(bus_error("Unlock", r, &err.e));
    (void)read_paths(reply.m);
    const char* prompt = nullptr;
    sd_bus_message_read(reply.m, "o", &prompt);
    return run_prompt(bus, prompt ? prompt : "/", timeout_s, notify);
}

void append_attrs(sd_bus_message* m, std::string_view kind, std::string_view key) {
    sd_bus_message_open_container(m, 'a', "{ss}");
    sd_bus_message_append(m, "{ss}", "application", "mpvx");
    if (!kind.empty()) sd_bus_message_append(m, "{ss}", "kind", std::string(kind).c_str());
    if (!key.empty()) sd_bus_message_append(m, "{ss}", "key", std::string(key).c_str());
    sd_bus_message_close_container(m);
}

// Unlocked + locked item paths matching the attributes.
Result<std::pair<std::vector<std::string>, std::vector<std::string>>> search(sd_bus* bus, std::string_view kind,
                                                                            std::string_view key) {
    Msg call;
    int r = sd_bus_message_new_method_call(bus, &call.m, kSvc, kSvcPath, kSvcIface, "SearchItems");
    if (r < 0) return std::unexpected(bus_error("SearchItems", r, nullptr));
    append_attrs(call.m, kind, key);
    BusErr err;
    Msg reply;
    r = sd_bus_call(bus, call.m, 0, &err.e, &reply.m);
    if (r < 0) return std::unexpected(bus_error("SearchItems", r, &err.e));
    auto unlocked = read_paths(reply.m);
    if (!unlocked) return std::unexpected(unlocked.error());
    auto locked = read_paths(reply.m);
    if (!locked) return std::unexpected(locked.error());
    return std::pair{std::move(*unlocked), std::move(*locked)};
}

Result<std::string> get_secret(sd_bus* bus, const std::string& session, const std::string& item) {
    BusErr err;
    Msg reply;
    int r = sd_bus_call_method(bus, kSvc, item.c_str(), kItemIface, "GetSecret", &err.e, &reply.m, "o", session.c_str());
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

Result<std::map<std::string, std::string>> get_attrs(sd_bus* bus, const std::string& item) {
    BusErr err;
    Msg reply;
    int r = sd_bus_get_property(bus, kSvc, item.c_str(), kItemIface, "Attributes", &err.e, &reply.m, "a{ss}");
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

Result<std::string> DbusSecretStore::get(std::string_view kind, std::string_view key) {
    MPVX_OPEN_BUS(bus);
    auto found = search(bus.b, kind, key);
    if (!found) return std::unexpected(found.error());
    auto [unlocked, locked] = std::move(*found);
    if (unlocked.empty() && locked.empty()) return fail(ErrorCode::NotFound, "No stored secret.");
    if (unlocked.empty()) {
        if (auto u = unlock(bus.b, locked, prompt_timeout_s, on_unlock_prompt); !u) return std::unexpected(u.error());
        unlocked = locked;
    }
    auto session = open_session(bus.b);
    if (!session) return std::unexpected(session.error());
    return get_secret(bus.b, *session, unlocked.front());
}

Result<void> DbusSecretStore::put(std::string_view kind, std::string_view key, std::string_view secret,
                                  std::string_view label) {
    MPVX_OPEN_BUS(bus);
    BusErr err;
    Msg alias;
    int r = sd_bus_call_method(bus.b, kSvc, kSvcPath, kSvcIface, "ReadAlias", &err.e, &alias.m, "s", "default");
    if (r < 0) return std::unexpected(bus_error("ReadAlias", r, &err.e));
    const char* coll_c = nullptr;
    sd_bus_message_read(alias.m, "o", &coll_c);
    const std::string coll = coll_c ? coll_c : "/";
    if (coll == "/") return fail(ErrorCode::Unsupported, "The system keyring has no default collection.");
    if (auto u = unlock(bus.b, {coll}, prompt_timeout_s, on_unlock_prompt); !u) return std::unexpected(u.error());
    auto session = open_session(bus.b);
    if (!session) return std::unexpected(session.error());

    Msg call;
    r = sd_bus_message_new_method_call(bus.b, &call.m, kSvc, coll.c_str(), kCollIface, "CreateItem");
    if (r < 0) return std::unexpected(bus_error("CreateItem", r, nullptr));
    sd_bus_message_open_container(call.m, 'a', "{sv}");
    sd_bus_message_open_container(call.m, 'e', "sv");
    sd_bus_message_append(call.m, "s", "org.freedesktop.Secret.Item.Label");
    sd_bus_message_append(call.m, "v", "s", std::string(label).c_str());
    sd_bus_message_close_container(call.m);
    sd_bus_message_open_container(call.m, 'e', "sv");
    sd_bus_message_append(call.m, "s", "org.freedesktop.Secret.Item.Attributes");
    sd_bus_message_open_container(call.m, 'v', "a{ss}");
    append_attrs(call.m, kind, key);
    sd_bus_message_close_container(call.m);
    sd_bus_message_close_container(call.m);
    sd_bus_message_close_container(call.m);
    sd_bus_message_open_container(call.m, 'r', "oayays");
    sd_bus_message_append(call.m, "o", session->c_str());
    sd_bus_message_append_array(call.m, 'y', "", 0);
    sd_bus_message_append_array(call.m, 'y', secret.data(), secret.size());
    sd_bus_message_append(call.m, "s", "text/plain");
    sd_bus_message_close_container(call.m);
    sd_bus_message_append(call.m, "b", 1);
    BusErr cerr;
    Msg reply;
    r = sd_bus_call(bus.b, call.m, 0, &cerr.e, &reply.m);
    if (r < 0) return std::unexpected(bus_error("CreateItem", r, &cerr.e));
    const char* item = nullptr;
    const char* prompt = nullptr;
    sd_bus_message_read(reply.m, "oo", &item, &prompt);
    return run_prompt(bus.b, prompt ? prompt : "/", prompt_timeout_s, on_unlock_prompt);
}

Result<void> DbusSecretStore::erase(std::string_view kind, std::string_view key) {
    MPVX_OPEN_BUS(bus);
    auto found = search(bus.b, kind, key);
    if (!found) return std::unexpected(found.error());
    auto [unlocked, locked] = std::move(*found);
    if (!locked.empty()) {
        if (auto u = unlock(bus.b, locked, prompt_timeout_s, on_unlock_prompt); !u) return std::unexpected(u.error());
        unlocked.insert(unlocked.end(), locked.begin(), locked.end());
    }
    for (const std::string& item : unlocked) {
        BusErr err;
        Msg reply;
        const int r = sd_bus_call_method(bus.b, kSvc, item.c_str(), kItemIface, "Delete", &err.e, &reply.m, "");
        if (r < 0) return std::unexpected(bus_error("Delete", r, &err.e));
        const char* prompt = nullptr;
        sd_bus_message_read(reply.m, "o", &prompt);
        if (auto p = run_prompt(bus.b, prompt ? prompt : "/", prompt_timeout_s, on_unlock_prompt); !p) return std::unexpected(p.error());
    }
    return {};
}

Result<std::vector<SecretStore::Item>> DbusSecretStore::list() {
    MPVX_OPEN_BUS(bus);
    auto found = search(bus.b, {}, {});
    if (!found) return std::unexpected(found.error());
    auto [unlocked, locked] = std::move(*found);
    if (!locked.empty()) {
        if (auto u = unlock(bus.b, locked, prompt_timeout_s, on_unlock_prompt); !u) return std::unexpected(u.error());
        unlocked.insert(unlocked.end(), locked.begin(), locked.end());
    }
    auto session = open_session(bus.b);
    if (!session) return std::unexpected(session.error());
    std::vector<Item> out;
    for (const std::string& item : unlocked) {
        auto attrs = get_attrs(bus.b, item);
        auto secret = get_secret(bus.b, *session, item);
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

Result<std::string> DbusSecretStore::get(std::string_view, std::string_view) {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
Result<void> DbusSecretStore::put(std::string_view, std::string_view, std::string_view, std::string_view) {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
Result<void> DbusSecretStore::erase(std::string_view, std::string_view) {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
Result<std::vector<SecretStore::Item>> DbusSecretStore::list() {
    return fail(ErrorCode::Unsupported, "The system keyring is not available.");
}
bool secret_service_available() { return false; }

#endif

std::shared_ptr<SecretStore> open_secret_store(const std::filesystem::path& state_dir, bool force_file, bool& fallback) {
    auto file = std::make_shared<FileSecretStore>(state_dir / "cloud-secrets.json");
    if (force_file || !secret_service_available()) {
        fallback = true;
        return file;
    }
    fallback = false;
    auto dbus = std::make_shared<DbusSecretStore>();
    // Migration (§4.6): secrets saved while no keyring was running move into it, then the file goes.
    std::error_code ec;
    if (std::filesystem::exists(file->path(), ec)) {
        if (auto items = file->list()) {
            bool all = true;
            for (const auto& it : *items) {
                all = dbus->put(it.kind, it.key, it.secret, std::format("mpvx: Google Drive ({})", it.key)).has_value() && all;
            }
            if (all) std::filesystem::remove(file->path(), ec);
        }
    }
    return dbus;
}

} // namespace mpvx::cloud
