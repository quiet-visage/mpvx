#include "gdrive/saving.hpp"

#include "cloud/json.hpp"
#include "cloud/links.hpp"
#include "cloud/listing.hpp"
#include "gdrive/calls.hpp"
#include "sdk/wire/account.hpp"
#include "sdk/wire/lifecycle.hpp"
#include "sdk/wire/player.hpp"
#include "sdk/wire/ui.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <utility>

namespace mpvx::gdrive {

using cloud::Account;
using cloud::AccountState;
using cloud::ErrorCode;
using cloud::Result;
using cloud::SaveTarget;
using cloud::TransferState;
using cloud::TransferView;

namespace {

using namespace std::chrono_literals;

constexpr auto kJobsInterval = 250ms;
constexpr auto kCookies = 3min;  // mpvx gives up after 2
constexpr std::size_t kMaxPlaylist = 5000;
constexpr std::size_t kMaxJobs = 200;  // that mpvx shows of one plugin
constexpr std::string_view kRuntimesSince = "2025.11.12";  // yt-dlp's option for them
constexpr std::string_view kSignInHint = "This video needs a sign-in. Choose your browser in Settings › Plugins.";
constexpr double kMegabyte = 1'000'000;

[[nodiscard]] std::unexpected<plugin::Error> refuse(std::string text) { return plugin::fail(plugin::ErrorCode::Internal, text, text); }

// --- Forms: see parse_form() in mpvx for what a field may have ---

using Field = std::map<std::string, glz::raw_json>;
template <class T>
[[nodiscard]] glz::raw_json raw(const T& v) {
    return glz::raw_json(cloud::json::write(v));
}
[[nodiscard]] Field field(const std::string& key, const std::string& kind, const std::string& label) {
    return {{"key", raw(key)}, {"kind", raw(kind)}, {"label", raw(label)}};
}
struct Choice {
    std::string value, label;
};

[[nodiscard]] std::string on_day(std::int64_t seconds) {
    const auto day = std::chrono::floor<std::chrono::days>(std::chrono::sys_seconds(std::chrono::seconds(seconds)));
    return std::format("{:%Y-%m-%d}", day);
}

[[nodiscard]] bool running(TransferState s) { return s == TransferState::Resolving || s == TransferState::Downloading || s == TransferState::Uploading; }

// If there are more than mpvx shows: what runs or needs the user comes first, and what is done last.
[[nodiscard]] int importance(TransferState s) {
    if (running(s)) return 0;
    if (s == TransferState::Failed || s == TransferState::Paused) return 1;
    return s == TransferState::Queued ? 2 : 3;
}

// --- Jobs ---

[[nodiscard]] proto::PageAction job_action(std::string label, std::string command, const std::string& id, const std::string& key = "id") {
    return {std::move(label), std::move(command), raw(std::map<std::string, std::string>{{key, id}}), std::nullopt};
}

[[nodiscard]] proto::JobParams to_job(const TransferView& v, bool other_window) {
    proto::JobParams j;
    j.id = v.id;
    j.title = v.title.empty() ? "Video" : v.title;
    j.detail = v.account_email.empty() ? v.folder_name : std::format("{} · {}", v.folder_name, v.account_email);
    j.unit = "MB";
    const double done = static_cast<double>(v.done_bytes) / kMegabyte, total = static_cast<double>(v.total_bytes) / kMegabyte;
    if (running(v.state) || v.state == TransferState::Paused) {
        j.phases.emplace();
        if (v.kind == cloud::TransferKind::Staged) {
            j.phases->push_back(v.preparing ? proto::JobPhase{"Prepare", done, total} : proto::JobPhase{"Prepare", total, total});
            j.phases->push_back(v.preparing ? proto::JobPhase{"Upload", 0, 0} : proto::JobPhase{"Upload", done, total});
        } else if (v.kind == cloud::TransferKind::Direct) {
            j.phases->push_back({"Upload", done, total});
        }
    }
    if (running(v.state) && v.eta_s >= 0) j.eta_s = v.eta_s;
    if (!v.error_message.empty()) j.message = v.error_message;
    std::vector<proto::PageAction> actions;
    switch (v.state) {
        case TransferState::Queued:
        case TransferState::Resolving:
        case TransferState::Downloading:
        case TransferState::Uploading:
            j.state = running(v.state) ? "running" : "queued";
            actions = {job_action("Pause", "pause", v.id), job_action("Cancel", "cancel", v.id)};
            break;
        case TransferState::Paused:
            j.state = "paused";
            actions = {job_action("Resume", "resume", v.id), job_action("Cancel", "cancel", v.id)};
            break;
        case TransferState::Failed:
            j.state = "failed";
            actions = {job_action("Try again", "retry", v.id), job_action("Remove", "remove", v.id)};
            break;
        case TransferState::Done:
            j.state = "done";
            if (!v.drive_file_id.empty()) actions.push_back(job_action("Open in Google Drive", "open-file", v.drive_file_id, "file"));
            actions.push_back(job_action("Remove", "remove", v.id));
            break;
        case TransferState::Cancelled: break;  // not shown
    }
    if (other_window) actions.clear();
    if (!actions.empty()) j.actions = std::move(actions);
    return j;
}

} // namespace

Tools find_js_runtime(Tools t, std::string_view path, const std::function<std::string(std::string_view)>& find) {
    struct Runtime {
        std::string_view program, name;
    };
    static constexpr Runtime known[]{{"deno", "deno"}, {"node", "node"}, {"bun", "bun"}, {"qjs", "quickjs"}, {"quickjs", "quickjs"}};
    t.js_runtime.clear();
    t.js_argument.clear();
    if (!path.empty()) {
        const std::string_view file = path.substr(path.rfind('/') + 1);
        const auto it = std::ranges::find_if(known, [&](const Runtime& r) { return file.starts_with(r.program); });
        if (it != std::ranges::end(known)) {
            t.js_runtime = it->name;
            t.js_argument = std::format("{}:{}", it->name, path);
        }
        return t;
    }
    for (const Runtime& r : known) {
        if (find(r.program).empty()) continue;
        t.js_runtime = r.name;
        if (r.name != "deno") t.js_argument = r.name;  // the only one that yt-dlp uses without being asked
        break;
    }
    return t;
}

Saving::Saving(Deps deps)
    : d_(std::move(deps))
    , transfers_({
          .state_dir = d_.state_dir,
          .staging_dir = d_.cache_dir / "staging",
          .api_for = [this](const std::string& account) { return d_.accounts.api(account); },
          .account = [this](const std::string& account) { return d_.accounts.account(account); },
          .prefs = [this] { return d_.settings().prefs; },
          .ensure_mpvx_folder = [this](const std::string& account) { return d_.accounts.mpvx_folder(account); },
          .ytdlp = [this](const std::string& url) { return ytdlp(url); },
          .have_ffmpeg = [this] { return tools().ffmpeg; },
          .on_changed = [this] { jobs_changed(); },
          .on_finished =
              [this](const TransferView& v) {
                  if (v.state == TransferState::Done) tell(d_.mpvx, "ui.notify", proto::NotifyParams{"Saved to Google Drive", v.title});
                  if (v.state == TransferState::Failed) tell(d_.mpvx, "ui.notify", proto::NotifyParams{"Couldn't save to Google Drive", std::format("{}: {}", v.title, v.error_message)});
              },
          .on_uploaded = d_.uploaded,
          .backoff_scale = d_.options.backoff_scale,
          .chunk_size = d_.options.upload_chunk,
          .start_workers = true,
      }) {}

Saving::~Saving() { stop(); }

void Saving::start() {
    transfers_.open();
    for (const TransferView& v : transfers_.views()) {
        if (v.state == TransferState::Cancelled) transfers_.remove(v.id);
    }
    transfers_.start();
    jobs_changed();
}

void Saving::stop() {
    pool_.stop();
    transfers_.stop();
}

Tools Saving::tools() const {
    std::lock_guard lock(mu_);
    return tools_;
}

bool Saving::has_transfers(std::string_view account) const {
    return std::ranges::any_of(transfers_.views(), [&](const TransferView& v) { return v.account == account && v.state != TransferState::Done && v.state != TransferState::Cancelled; });
}

void Saving::find_tools() {
    const Settings s = d_.settings();
    Tools t;
    t.known = true;
    t.ytdlp = cloud::probe_ytdlp_version(s.prefs.ytdlp_path.empty() ? "yt-dlp" : s.prefs.ytdlp_path);
    t.ffmpeg = !cloud::find_executable("ffmpeg").empty();
    t = find_js_runtime(std::move(t), s.js_runtime, [](std::string_view name) { return cloud::find_executable(name); });
    if (t.ytdlp < kRuntimesSince) t.js_argument.clear();
    {
        std::lock_guard lock(mu_);
        if (tools_ == t) return;
        tools_ = std::move(t);
    }
    d_.changed();
}

// Sites replace their cookies often, so mpvx is asked before every run. Without them it often works too.
cloud::YtdlpConfig Saving::ytdlp(const std::string& url) const {
    cloud::YtdlpConfig c;
    if (const std::string path = d_.settings().prefs.ytdlp_path; !path.empty()) c.binary = path;
    c.js_runtime = tools().js_argument;
    c.sign_in_hint = kSignInHint;
    const auto r = ask<proto::CookiesGetResult>(d_.mpvx, "cookies.get", proto::CookiesGetParams{url}, kCookies);
    if (r) c.cookies = std::make_shared<cloud::CookieFile>(r->cookies);
    else if (r.error().code == plugin::ErrorCode::NotNow) c.sign_in_hint = "This video needs a sign-in. Try again, and allow the use of your browser's sign-in.";
    else if (r.error().code == plugin::ErrorCode::Unavailable && has_text(r.error())) c.sign_in_hint = r.error().user_message;
    return c;
}

Result<std::string> Saving::run_ytdlp(const std::string& url, const std::string& format, bool playlist, Cancel cancel) const {
    const cloud::YtdlpConfig c = ytdlp(url);
    sdk::ProcessOptions o;
    o.capture_stdout = true;
    o.cancel = &cancel;
    auto r = cloud::run_ytdlp(c, cloud::resolve_argv(c, url, format, playlist), o);
    if (!r) return std::unexpected(r.error());
    if (r->exit_code == 0) return std::move(r->stdout_data);
    if (tools().known && tools().ytdlp.empty()) return cloud::fail(ErrorCode::Process, "yt-dlp not found. Install it to save videos.");
    std::string line;
    for (const std::string& l : r->tail) {
        if (l.starts_with("ERROR:")) line = l;
    }
    if (line.contains("Sign in") || line.contains("cookies")) return cloud::fail(ErrorCode::Process, c.sign_in_hint, 0, line);
    return cloud::fail(ErrorCode::Process, std::format("{} Updating yt-dlp often fixes this.", line.empty() ? "yt-dlp failed." : line), 0, line);
}

// --- Commands -------------------------------------------------------------------------------------

plugin::Result<void> Saving::save_playing(Cancel cancel) {
    const auto r = ask<proto::YtdlResult>(d_.mpvx, "player.ytdl", proto::Empty{});
    if (!r) {
        plugin::Error e = r.error();
        if (!has_text(e)) e.user_message = "Only online videos can be saved to Google Drive.";
        return std::unexpected(std::move(e));
    }
    Request q{r->webpage_url, "", r->info.str};
    if (const auto info = cloud::parse_info_json(q.info)) q.title = info->title.value_or("");
    const auto to = ask_target(q, false);
    return to ? save(std::move(q), *to, cancel) : std::unexpected(to.error());
}

plugin::Result<void> Saving::save_address(Cancel cancel) {
    Request q;
    const auto to = ask_target(q, true);
    return to ? save(std::move(q), *to, cancel) : std::unexpected(to.error());
}

// The default first, then the "mpvx" folder of each account.
std::vector<Saving::Target> Saving::targets() const {
    std::vector<Target> out;
    const auto accounts = d_.accounts.checked_accounts();
    const auto usable = [](const Account& a) { return a.state == AccountState::Connected && a.can_write; };
    if (const auto t = d_.accounts.target()) {
        const auto a = std::ranges::find(accounts, t->account, &Account::id);
        if (a != accounts.end() && usable(*a)) out.push_back({*t, std::format("{} · {}", t->folder_name.empty() ? "mpvx" : t->folder_name, a->email)});
    }
    for (const Account& a : accounts) {
        const bool there = std::ranges::any_of(out, [&](const Target& t) { return t.to.account == a.id && (t.to.folder_id.empty() || t.to.folder_id == a.mpvx_folder_id); });
        if (usable(a) && !there && out.size() < 30) out.push_back({{a.id, "", "mpvx"}, std::format("mpvx · {}", a.email)});
    }
    return out;
}

plugin::Result<SaveTarget> Saving::ask_target(Request& r, bool with_address) {
    if (transfers_.open(); transfers_.read_only()) return refuse("Transfers are managed by another mpvx window.");
    const auto list = targets();
    if (list.empty()) {
        const auto accounts = d_.accounts.accounts();
        const auto a = std::ranges::find_if(accounts, [](const Account& x) { return x.can_write && !x.status_message.empty(); });
        if (a != accounts.end()) return refuse(std::format("{}: {}", a->email, a->status_message));
        return refuse("Connect a Google account that can save to Drive first, in Settings › Plugins › Google Drive.");
    }
    constexpr std::string_view other = "other";
    std::vector<Choice> choices;
    for (std::size_t i = 0; i < list.size(); ++i) choices.push_back({std::to_string(i), label_text(list[i].label, 60)});
    choices.push_back({std::string(other), "Another folder…"});
    std::vector<Field> fields;
    if (with_address) {
        fields.push_back(field("url", "text", "Address of the video"));
        fields.back()["placeholder"] = raw(std::string("https://"));
        fields.back()["max_length"] = raw(4096);
        fields.back()["default"] = raw(std::string());
    }
    fields.push_back(field("target", "choice", "Save to"));
    fields.back()["options"] = raw(choices);
    fields.back()["default"] = raw(std::string("0"));
    proto::FormParams form{"Save to Google Drive", std::nullopt, raw(fields), "Save"};
    if (!r.title.empty()) form.text = r.title;
    struct Answer {
        std::string url, target;
    };
    const auto answer = ask<proto::FormResult>(d_.mpvx, "ui.form", form, kForTheUser);
    if (!answer) return std::unexpected(answer.error());
    const auto values = cloud::json::read<Answer>(answer->values.str);
    if (!values) return refuse("The answer can't be used.");
    if (with_address) {
        r.url = values->url;
        std::erase_if(r.url, [](char c) { return static_cast<unsigned char>(c) <= ' ' || c == 0x7f; });
        if (!r.url.starts_with("https://") && !r.url.starts_with("http://")) return refuse("Enter the address of a video, such as https://example.com/video.");
    }
    if (values->target != other) {
        const auto i = cloud::parse_u64(values->target);
        return list[i && *i < list.size() ? *i : 0].to;
    }
    auto folder = ask<proto::PickFolderResult>(d_.mpvx, "ui.pick_folder", proto::PickFolderParams{"Save to Google Drive", "save", list.front().to.account}, kForTheUser);
    if (!folder) return std::unexpected(folder.error());
    const bool own = folder->folder == "mpvx-folder";
    return SaveTarget{std::move(folder->space), own ? std::string() : std::move(folder->folder), std::move(folder->name)};
}

// Asks if it is there already. False: the user doesn't want another copy.
plugin::Result<bool> Saving::save_again(const std::string& key, const SaveTarget& to) {
    const auto api = d_.accounts.api(to.account);
    if (key.empty() || !api) return true;
    const auto found = api->find_by_app_property("mpvx_src", key);
    if (!found || found->files.empty()) return true;
    const auto& f = found->files.front();
    std::string where = "Google Drive";
    if (f.parents && !f.parents->empty()) {
        if (const auto p = api->get_file(f.parents->front(), "name"); p && p->name) where = std::format("the folder “{}”", *p->name);
    }
    const std::int64_t when = f.createdTime ? cloud::parse_rfc3339_ns(*f.createdTime) / 1'000'000'000 : 0;
    const auto answer = ask<proto::ConfirmResult>(
        d_.mpvx, "ui.confirm",
        proto::ConfirmParams{"This video is in your Drive already", std::format("It was saved to {}{}.", where, when > 0 ? " on " + on_day(when) : ""), "Save another copy", std::nullopt}, kForTheUser);
    if (!answer) return std::unexpected(answer.error());
    return answer->confirmed;
}

plugin::Result<std::optional<std::size_t>> Saving::save_playlist(const Request& r, const SaveTarget& to, Cancel cancel) {
    const auto json = run_ytdlp(r.url, {}, true, cancel);
    if (!json) return std::nullopt;  // the next question to yt-dlp shows what is wrong
    const auto list = cloud::parse_playlist_json(*json);
    if (!list || list->_type != "playlist" || !list->entries || list->entries->empty()) return std::nullopt;
    const auto& entries = *list->entries;
    const std::string title = list->title.value_or("Playlist");
    std::vector<Choice> choices;
    for (std::size_t i = 0; i < std::min(entries.size(), kMaxPlaylist); ++i) {
        choices.push_back({std::to_string(i), label_text(entries[i].title.value_or(entries[i].url.value_or("")), 200)});
    }
    std::vector<std::string> all;
    for (const Choice& c : choices) all.push_back(c.value);
    std::vector<Field> fields{field("videos", "checklist", "Videos"), field("folder", "toggle", "Put them in a folder of their own")};
    fields[0]["options"] = raw(choices);
    fields[0]["default"] = raw(all);
    fields[1]["default"] = raw(true);
    fields[1]["help"] = raw(std::format("Its name is “{}”.", label_text(title, 200, "Playlist")));
    struct Answer {
        std::vector<std::string> videos;
        bool folder{true};
    };
    const auto answer = ask<proto::FormResult>(d_.mpvx, "ui.form", proto::FormParams{title, std::format("{} videos", choices.size()), raw(fields), "Save"}, kForTheUser);
    if (!answer) return std::unexpected(answer.error());
    const auto values = cloud::json::read<Answer>(answer->values.str);
    if (!values) return refuse("The answer can't be used.");
    std::size_t count = 0;
    for (const std::string& v : values->videos) {
        const auto i = cloud::parse_u64(v);
        if (!i || *i >= entries.size()) continue;
        const auto& e = entries[*i];
        cloud::wire::TransferRecord t;
        t.account = to.account;
        t.folder_id = to.folder_id;
        t.folder_name = to.folder_name;
        t.page_url = e.webpage_url.value_or(e.url.value_or(""));
        if (t.page_url.empty()) continue;
        t.title = e.title.value_or("");
        t.format = cloud::effective_format(d_.settings().prefs.save_format, tools().ffmpeg);
        t.kind = "staged";
        if (values->folder) t.playlist_folder = title;
        (void)transfers_.add(std::move(t));
        ++count;
    }
    return count;
}

plugin::Result<void> Saving::save(Request r, const SaveTarget& to, Cancel cancel) {
    const auto toast = [&](std::string text) { tell(d_.mpvx, "ui.toast", proto::ToastParams{plugin::truncate_chars(text, 200)}); };
    cloud::wire::TransferRecord t;
    t.account = to.account;
    t.folder_id = to.folder_id;
    t.folder_name = to.folder_name;
    t.title = r.title;
    std::string key;
    std::string page;  // where the transfer will use the browser's sign-in, if the user hasn't been asked for it yet
    if (const auto link = cloud::parse_drive_link(r.url)) {
        // It is on Drive already: Google copies it.
        const auto api = d_.accounts.api(to.account);
        if (!api) return refuse("This account needs to sign in again.");
        const auto f = api->get_file(link->id, "name,size");
        if (!f) return std::unexpected(to_mpvx(f.error()));
        t.kind = "copy";
        t.page_url = link->id;
        t.title = f->name.value_or("");
        t.total_bytes = f->size ? cloud::parse_u64(*f->size).value_or(0) : 0;
        key = "gdrive:" + link->id;
    } else {
        const bool played = !r.info.empty();
        if (!played) {
            toast("Looking at the video…");
            const auto count = save_playlist(r, to, cancel);
            if (!count) return std::unexpected(count.error());
            if (*count) {
                if (**count > 0) toast(std::format("Saving {} videos to Google Drive.", **count));
                return {};
            }
            auto json = run_ytdlp(r.url, cloud::effective_format(d_.settings().prefs.save_format, tools().ffmpeg), false, cancel);
            if (!json) return std::unexpected(to_mpvx(json.error()));
            r.info = std::move(*json);
        }
        const auto info = cloud::parse_info_json(r.info);
        if (!info) return refuse("yt-dlp's answer can't be read. Updating yt-dlp often fixes this.");
        const auto plan = cloud::plan_transfer(*info);
        if (!plan) return std::unexpected(to_mpvx(plan.error()));  // live, or protected
        t.page_url = r.url;
        t.title = plan->title;
        t.source_key = key = plan->source_key;
        t.kind = plan->kind == cloud::TransferKind::Staged ? "staged" : "direct";
        if (played && t.kind == "staged") page = plan->webpage_url.empty() ? r.url : plan->webpage_url;
        t.format = cloud::effective_format(d_.settings().prefs.save_format, tools().ffmpeg);
    }
    if (cancel) return plugin::fail(plugin::ErrorCode::Cancelled, "cancelled");
    const auto again = save_again(key, to);
    if (!again) return std::unexpected(again.error());
    if (!*again) return {};
    if (!page.empty()) (void)ytdlp(page);  // mpvx asks the user only during a command
    const std::string title = t.title;
    (void)transfers_.add(std::move(t), std::move(r.info));
    toast(title.empty() ? "Saving the video to Google Drive." : std::format("Saving “{}” to Google Drive.", plugin::truncate_chars(title, 100)));
    return {};
}

// --- Transfers ------------------------------------------------------------------------------------

void Saving::change(std::string_view verb, const std::string& id) {
    if (verb == "retry") {
        // Its page may need the browser's sign-in, and mpvx asks the user for that only during a command.
        if (const auto r = transfers_.record(id); r && r->kind != "copy") (void)ytdlp(r->page_url);
    }
    if (verb == "pause") transfers_.pause(id);
    else if (verb == "resume") transfers_.resume(id);
    else if (verb == "retry") transfers_.retry(id);
    else if (verb == "cancel") transfers_.cancel(id);
    else if (verb == "remove") transfers_.remove(id);
}

void Saving::cancel_all(const std::string& account) {
    for (const TransferView& v : transfers_.views()) {
        if (v.account != account) continue;
        transfers_.cancel(v.id);
        transfers_.remove(v.id);
    }
}

void Saving::jobs_changed() {
    if (showing_.exchange(true)) return;
    pool_.post([this] { show_jobs(); }, kJobsInterval);
}

void Saving::show_jobs() {
    showing_ = false;  // first: what changes from here on is shown next time
    auto views = transfers_.views();
    const bool other = transfers_.read_only();
    std::erase_if(views, [](const TransferView& v) { return v.state == TransferState::Cancelled; });
    const bool unfinished = std::ranges::any_of(views, [](const TransferView& v) { return running(v.state) || v.state == TransferState::Queued; });
    if (views.size() > kMaxJobs) {
        std::ranges::stable_sort(views, {}, [](const TransferView& v) { return importance(v.state); });
        views.resize(kMaxJobs);
    }
    std::map<std::string, std::string> now;
    for (const TransferView& v : views) now.emplace(v.id, proto::encode(to_job(v, other)));
    const auto before = std::exchange(shown_, now);
    // First, to make room for the others.
    for (const auto& [id, job] : before) {
        if (!now.contains(id)) tell(d_.mpvx, "jobs.remove", proto::JobRemoveParams{id});
    }
    for (const TransferView& v : views) {  // in the order in which they were added
        const std::string& job = now.at(v.id);
        const auto it = before.find(v.id);
        if (it == before.end() || it->second != job) d_.mpvx.send("jobs.update", job, {});
    }
    // They go on the next time mpvx starts, not only when Drive is needed.
    const bool wanted = unfinished && d_.settings().prefs.resume_transfers_on_start;
    if (!other && autostart_ != wanted) {
        autostart_ = wanted;
        tell(d_.mpvx, "plugin.set_autostart", proto::SetAutostartParams{wanted});
    }
}

} // namespace mpvx::gdrive
