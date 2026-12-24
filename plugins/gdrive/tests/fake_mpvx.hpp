#pragma once

// The plugin on a thread of this program, with a small stand-in for mpvx on the other end of the
// connection. It keeps passwords, folders and lists, plays the browser, and answers dialogs with
// what a test has prepared.

#include "cloud/json.hpp"
#include "gdrive/plugin.hpp"
#include "gdrive/uri.hpp"
#include "sdk/client.hpp"
#include "sdk/transport.hpp"
#include "sdk/wire/account.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/lifecycle.hpp"
#include "sdk/wire/player.hpp"
#include "sdk/wire/source.hpp"
#include "sdk/wire/ui.hpp"
#include "support/fake_google.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mpvx::test {

namespace proto = plugin::wire;

inline const std::string kClientId = "1234-abc.apps.googleusercontent.com";
// client_secret.json, base64
inline std::string client_file(std::string_view id = kClientId, std::string_view secret = "GOCSPX-one") {
    return glz::write_base64(std::format(R"({{"installed":{{"client_id":"{}","project_id":"my-mpvx","client_secret":"{}"}}}})", id, secret));
}

// Of an address with percent escapes.
inline std::string query_value(std::string_view url, std::string_view key) {
    std::string out;
    const std::string start = std::format("{}=", key);
    auto at = url.find("?" + start);
    if (at == std::string_view::npos) at = url.find("&" + start);
    if (at == std::string_view::npos) return out;
    std::string_view v = url.substr(at + 1 + start.size());
    v = v.substr(0, v.find('&'));
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '%' && i + 2 < v.size()) {
            out += static_cast<char>(std::stoi(std::string(v.substr(i + 1, 2)), nullptr, 16));
            i += 2;
        } else {
            out += v[i];
        }
    }
    return out;
}

// What mpvx would refuse in the fields of a form, or "".
inline std::string bad_fields(std::string_view fields) {
    const auto all = cloud::json::read<std::vector<std::map<std::string, glz::raw_json>>>(fields);
    if (!all || all->empty()) return "no fields";
    const auto odd = [](const std::string& s, std::ptrdiff_t max) {
        const auto chars = std::ranges::count_if(s, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; });
        return chars < 1 || chars > max || std::ranges::any_of(s, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
    };
    for (const auto& f : *all) {
        const auto text = [&](const char* key) { return f.contains(key) ? cloud::json::read<std::string>(f.at(key).str).value_or("") : std::string("x"); };
        const bool list = text("kind") == "checklist";
        if (odd(text("label"), 64) || odd(text("placeholder"), 64) || odd(text("help"), 300)) return "a text of " + text("key");
        if (!f.contains("options")) continue;
        struct Option {
            std::string value, label;
        };
        const auto options = cloud::json::read<std::vector<Option>>(f.at("options").str);
        if (!options || options->size() < (list ? 1 : 2) || options->size() > (list ? 5000 : 32)) return "the options of " + text("key");
        if (std::ranges::any_of(*options, [&](const Option& o) { return odd(o.value, list ? 256 : 64) || odd(o.label, list ? 300 : 64); })) return "an option of " + text("key");
    }
    return "";
}

class FakeMpvx {
public:
    using Outcome = sdk::Client::Outcome;
    using Answer = std::function<Outcome(const std::string& params)>;
    struct List {
        std::map<std::string, proto::NodeWire> nodes, next;
        std::optional<std::string> cursor;
        bool syncing{false}, replacing{false};
        int pages{0}, syncs{0};
    };

    TempDir tmp{"gdrive"};
    FakeGoogle google;
    gdrive::Options options;
    std::string settings{"{}"};
    std::string scope{"https://www.googleapis.com/auth/drive.readonly https://www.googleapis.com/auth/drive.file"};

    FakeMpvx() {
        options.endpoints = google.endpoints();
        options.endpoints.auth = "https://accounts.google.com/o/oauth2/v2/auth";
        options.backoff_scale = 0.0;
        options.recheck = std::chrono::milliseconds(100);
        google.set_user("me1", "me@example.com", "Me");
        google.set_root_id("ROOT");
    }
    ~FakeMpvx() { stop(); }
    FakeMpvx(const FakeMpvx&) = delete;
    FakeMpvx& operator=(const FakeMpvx&) = delete;

    void start() {
        int pair[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
        plugin_ = std::thread([fd = pair[0], o = options, this] { result_ = gdrive::run(*sdk::in_process_transport(fd), o); });
        transport_ = sdk::in_process_transport(pair[1]);
        client_ = std::make_unique<sdk::Client>(*transport_, sdk::Client::Handlers{.on_request = [this](const plugin::Request& r) { client_->reply(r.id, handle(r.method, r.params)); },
                                                                                     .on_notification = [](const plugin::Notification&) {}});
        mpvx_ = std::thread([this] { client_->run(); });
        proto::InitializeParams p;
        p.protocol = 1;
        p.host = {"mpvx", "0.2.0", "linux"};
        p.instance = "1";
        p.paths = {(tmp.path / "state").string(), (tmp.path / "cache").string(), (tmp.path / "run").string()};
        p.settings = glz::raw_json(settings);
        p.folders = folders();
        std::filesystem::create_directories(p.paths.state);
        std::filesystem::create_directories(p.paths.cache);
        REQUIRE(call("initialize", proto::encode(p)) == R"({"protocol":1,"subscribe":["ping"]})");
    }
    // As mpvx does when it quits. Returns what the plugin ended with.
    int stop() {
        if (!client_) return -1;
        (void)client_->call("shutdown", "{}", std::chrono::seconds(5));
        plugin_.join();
        client_->stop();
        mpvx_.join();
        client_.reset();
        transport_.reset();
        std::lock_guard lock(mu);
        roots.clear();
        jobs.clear();
        for (auto& [space, list] : lists) list.syncing = list.replacing = false;
        return result_;
    }
    // The connection breaks: what the plugin sees when mpvx is killed.
    void cut() {
        client_->stop();
        mpvx_.join();
        client_.reset();
        transport_.reset();
        plugin_.join();
    }

    // --- What mpvx asks ---
    [[nodiscard]] Outcome try_call(const std::string& method, const std::string& params) { return client_->call(method, params, std::chrono::seconds(20)); }
    std::string call(const std::string& method, const std::string& params) {
        const auto r = try_call(method, params);
        INFO(method << " " << params << ": " << (r ? "" : r.error().message));
        REQUIRE(r);
        return *r;
    }
    void notify(const std::string& method, const std::string& params) { client_->notify(method, params); }
    // `context`: more members of the context, such as "\"uri\":\"…\""
    [[nodiscard]] Outcome run(const std::string& command, const std::string& args = "{}", const std::string& context = "") {
        {
            std::lock_guard lock(mu);
            ++commands_;
        }
        auto r = try_call("command.run", std::format(R"({{"command":"{}","args":{},"context":{{"source":"page"{}{}}}}})", command, args, context.empty() ? "" : ",", context));
        std::lock_guard lock(mu);
        --commands_;
        return r;
    }
    // "" or what the user is told.
    std::string refused(const std::string& command, const std::string& args = "{}", const std::string& context = "") {
        const auto r = run(command, args, context);
        return r ? "" : r.error().user_message;
    }
    // Asks for the list and waits for its last page.
    void sync(const std::string& space = "me1") {
        std::string params;
        int before = 0;
        {
            std::lock_guard lock(mu);
            List& l = lists[space];
            REQUIRE_FALSE(l.syncing);
            l.syncing = true;
            l.replacing = false;
            before = l.syncs;
            params = proto::encode_with_nulls(proto::SyncParams{space, l.cursor});
        }
        REQUIRE(call("library.sync", params) == "null");
        REQUIRE(wait_until([&] {
            std::lock_guard lock(mu);
            return lists[space].syncs > before;
        }));
    }

    // --- What the user does ---
    // The next dialog of this kind gets this answer.
    void will(const std::string& method, Answer a) {
        std::lock_guard lock(mu);
        answers_[method].push_back(std::move(a));
    }
    void will(const std::string& method, std::string json) {
        will(method, [json = std::move(json)](const std::string&) { return Outcome(json); });
    }
    void will_not(const std::string& method, plugin::ErrorCode code = plugin::ErrorCode::Cancelled, std::string text = "") {
        will(method, [code, text](const std::string&) { return Outcome(plugin::fail(code, "no", text)); });
    }
    // In the browser. `error` as Google sends it.
    void will_sign_in(const std::string& error = "") {
        will("auth.open", [this, error](const std::string& params) {
            const auto p = proto::decode<proto::AuthOpenParams>(params);
            REQUIRE(p);
            {
                std::lock_guard lock(mu);
                opened = p->url;
            }
            if (!error.empty()) return Outcome(proto::encode(proto::AuthOpenResult{{{"error", error}}}));
            google.set_granted_scope(scope);
            google.issue_code("code-1");
            return Outcome(proto::encode(proto::AuthOpenResult{{{"code", "code-1"}}}));
        });
    }
    // Imports the client and signs in.
    void connect() {
        will("ui.pick_file", std::format(R"({{"name":"client_secret.json","data":"{}"}})", client_file()));
        REQUIRE(run("import-client"));
        will_sign_in();
        const auto r = run("sign-in");
        INFO((r ? "" : r.error().message));
        REQUIRE(r);
        REQUIRE(wait_until([&] { return state_of("me1") == "ready"; }));
    }

    // --- What mpvx knows ---
    std::vector<std::string> folders() {
        std::lock_guard lock(mu);
        return user;
    }
    std::optional<proto::Root> root(const std::string& uri) {
        std::lock_guard lock(mu);
        const auto it = std::ranges::find(roots, uri, &proto::Root::uri);
        return it == roots.end() ? std::nullopt : std::optional(*it);
    }
    std::string state_of(const std::string& account) {
        const auto r = root(std::format("gdrive://{}/root", account));
        return r ? r->state : "";
    }
    // "name<parents" of every entry, sorted by name.
    std::vector<std::string> listed(const std::string& space = "me1") {
        std::vector<std::string> out;
        std::lock_guard lock(mu);
        for (const auto& [id, n] : lists[space].nodes) {
            std::string line = n.name + "<";
            for (const std::string& p : n.parents.value_or(std::vector<std::string>())) line += (line.ends_with('<') ? "" : ",") + p;
            out.push_back(line);
        }
        std::ranges::sort(out);
        return out;
    }
    std::optional<proto::NodeWire> node(const std::string& id, const std::string& space = "me1") {
        std::lock_guard lock(mu);
        const auto it = lists[space].nodes.find(id);
        return it == lists[space].nodes.end() ? std::nullopt : std::optional(it->second);
    }
    std::optional<proto::PageRow> row(const std::string& title) {
        std::lock_guard lock(mu);
        for (const auto& s : page.sections) {
            const auto it = std::ranges::find(s.rows, title, &proto::PageRow::title);
            if (it != s.rows.end()) return *it;
        }
        return std::nullopt;
    }
    std::vector<std::string> buttons(const std::string& title) {
        std::vector<std::string> out;
        const auto r = row(title);
        if (r && r->actions) {
            for (const auto& a : *r->actions) out.push_back(a.label);
        }
        return out;
    }
    std::vector<std::string> sections() {
        std::vector<std::string> out;
        std::lock_guard lock(mu);
        for (const auto& s : page.sections) out.push_back(s.title);
        return out;
    }
    std::string password(const std::string& key) {
        std::lock_guard lock(mu);
        const auto it = secrets.find(key);
        return it == secrets.end() ? "" : it->second;
    }
    std::vector<proto::JobParams> all_jobs() {
        std::lock_guard lock(mu);
        std::vector<proto::JobParams> out;
        for (const auto& [id, j] : jobs) out.push_back(j);
        return out;
    }
    std::vector<std::string> shown(const std::string& method) {
        std::lock_guard lock(mu);
        return asked_[method];
    }
    // Waits a little: the answer to a command can be here before what was sent just before it.
    bool said(std::string_view text) {
        return wait_until([&] {
            return std::ranges::any_of(shown("ui.toast"), [&](const std::string& t) {
                const auto p = proto::decode<proto::ToastParams>(t);
                return p && p->text.contains(text);
            });
        });
    }

    std::mutex mu;  // of everything below
    std::map<std::string, std::string> secrets;
    plugin::ErrorCode keyring_problem{};  // for secrets.get
    std::vector<std::string> user;
    std::vector<proto::Root> roots;
    std::map<std::string, List> lists;
    proto::PageUiParams page;
    std::map<std::string, proto::JobParams> jobs;
    std::optional<bool> autostart;
    std::string opened;  // in the browser
    std::string wrong;   // the first thing the plugin did that mpvx refuses

private:
    [[nodiscard]] Outcome refuse(const std::string& why) {
        if (wrong.empty()) wrong = why;
        return plugin::fail(plugin::ErrorCode::InvalidParams, why);
    }
    // On the thread that reads the plugin's messages.
    [[nodiscard]] Outcome handle(const std::string& method, const std::string& params) {
        Answer answer;
        {
            std::lock_guard lock(mu);
            asked_[method].push_back(params);
            if (method.starts_with("secrets.")) return password_call(method, params);
            if (method == "source.roots") return take_roots(params);
            if (method == "library.page") return take_page(params);
            if (method == "ui.page") {
                auto p = proto::decode<proto::PageUiParams>(params);
                if (!p) return refuse("ui.page: " + p.error().message);
                page = std::move(*p);
                return "null";
            }
            if (method == "jobs.update") {
                auto p = proto::decode<proto::JobParams>(params);
                if (!p) return refuse("jobs.update: " + p.error().message);
                if (!jobs.contains(p->id) && jobs.size() >= 200) return refuse("too many jobs");
                jobs[p->id] = std::move(*p);
                return "null";
            }
            if (method == "jobs.remove") {
                const auto p = proto::decode<proto::JobRemoveParams>(params);
                if (p) jobs.erase(p->id);
                return "null";
            }
            if (method == "plugin.set_autostart") {
                const auto p = proto::decode<proto::SetAutostartParams>(params);
                if (p) autostart = p->enabled;
                return "null";
            }
            if (method == "ui.toast" || method == "ui.notify") return "null";
            if (method == "auth.begin") return proto::encode(proto::AuthBeginResult{"s1", "http://127.0.0.1:1234"});
            const bool dialog = method == "auth.open" || method == "ui.form" || method == "ui.confirm" || method == "ui.pick_file" || method == "ui.pick_folder";
            if (dialog && commands_ == 0) return refuse(method + " without a command");
            if (method == "ui.form") {
                const auto p = proto::decode<proto::FormParams>(params);
                if (!p) return refuse("ui.form: " + p.error().message);
                if (const std::string bad = bad_fields(p->fields.str); !bad.empty()) return refuse("ui.form: " + bad);
            }
            auto& ready = answers_[method];
            if (ready.empty()) {
                if (dialog) return refuse(method + " wasn't expected: " + params);
                return plugin::fail(plugin::ErrorCode::NotFound, "not in this test");
            }
            answer = std::move(ready.front());
            ready.pop_front();
        }
        return answer(params);
    }
    [[nodiscard]] Outcome password_call(const std::string& method, const std::string& params) {
        if (method == "secrets.set") {
            const auto p = proto::decode<proto::SecretSetParams>(params);
            if (!p) return refuse("secrets.set");
            secrets[p->key] = p->value;
            return "null";
        }
        const auto p = proto::decode<proto::SecretKeyParams>(params);
        if (!p) return refuse(method);
        if (method == "secrets.delete") {
            secrets.erase(p->key);
            return "null";
        }
        if (keyring_problem != plugin::ErrorCode{}) return plugin::fail(keyring_problem, "locked", "Your keyring is locked.");
        const auto it = secrets.find(p->key);
        if (it == secrets.end()) return plugin::fail(plugin::ErrorCode::NotFound, "no such key");
        return proto::encode(proto::SecretGetResult{it->second});
    }
    [[nodiscard]] Outcome take_roots(const std::string& params) {
        auto p = proto::decode<proto::RootsParams>(params);
        if (!p) return refuse("source.roots: " + p.error().message);
        proto::RootsResult r;
        for (const std::string& uri : p->forget.value_or(std::vector<std::string>())) {
            if (commands_ == 0) return refuse("forget without a command");
            std::erase(user, uri);
        }
        for (const proto::Root& x : p->roots) {
            const auto a = gdrive::parse_address(x.uri);
            if (!a || a->account != x.space || x.name.empty() || x.folder.empty()) return refuse("a bad folder: " + x.uri);
            if (!x.add.value_or(false)) continue;
            if (std::ranges::contains(user, x.uri)) {
                r.refused.push_back({x.uri, "already_added"});
            } else {
                user.push_back(x.uri);
                r.added.push_back(x.uri);
            }
        }
        roots = std::move(p->roots);
        return proto::encode(r);
    }
    [[nodiscard]] Outcome take_page(const std::string& params) {
        auto p = proto::decode<proto::PageParams>(params);
        if (!p) return refuse("library.page: " + p.error().message);
        List& l = lists[p->space];
        ++l.pages;
        if (!l.syncing && (!p->done || p->reset.value_or(false) || p->cursor)) return refuse("a page without library.sync");
        if (p->reset.value_or(false)) {
            l.next.clear();
            l.replacing = true;
        }
        auto& to = l.replacing ? l.next : l.nodes;
        if (p->upsert.value_or(std::vector<proto::NodeWire>()).size() + p->remove.value_or(std::vector<std::string>()).size() > 1000) return refuse("a page is too long");
        for (const std::string& id : p->remove.value_or(std::vector<std::string>())) to.erase(id);
        for (proto::NodeWire& n : p->upsert ? *p->upsert : std::vector<proto::NodeWire>()) {
            if (n.name.empty() || n.kind.empty() || (n.parents && n.parents->size() > 32)) return refuse("a bad entry: " + n.id);
            to[n.id] = std::move(n);
        }
        // Without either of the two, the page isn't the last one of a sync, but about something else.
        if (!p->done || !l.syncing || (!p->cursor && !p->reset.value_or(false))) return "null";
        if (std::exchange(l.replacing, false)) l.nodes = std::exchange(l.next, {});
        l.cursor = std::move(p->cursor);
        l.syncing = false;
        ++l.syncs;
        return "null";
    }

    std::map<std::string, std::deque<Answer>> answers_;
    std::map<std::string, std::vector<std::string>> asked_;
    int commands_{0};
    int result_{-1};
    std::unique_ptr<sdk::Transport> transport_;
    std::unique_ptr<sdk::Client> client_;
    std::thread plugin_, mpvx_;
};

inline FakeFile drive_file(std::string id, std::string name, std::string parent, std::string mime = "video/x-matroska") {
    FakeFile f;
    f.id = std::move(id);
    f.name = std::move(name);
    f.mime = std::move(mime);
    if (!parent.empty()) f.parents = {std::move(parent)};
    f.content = "0123456789";
    return f;
}
inline FakeFile drive_folder(std::string id, std::string name, std::string parent) {
    return drive_file(std::move(id), std::move(name), std::move(parent), "application/vnd.google-apps.folder");
}

} // namespace mpvx::test
