#include "app/cloud_controller.hpp"

#include "mpvx/format_bytes.hpp"

#include <chrono>
#include <cmath>
#include <fstream>
#include <sstream>

namespace mpvx::app {

#if MPVX_HAS_CLOUD
namespace {

constexpr const char* kConsoleUrls[] = {
    "https://console.cloud.google.com/projectcreate",
    "https://console.cloud.google.com/apis/library/drive.googleapis.com",
    "https://console.cloud.google.com/auth/overview",
    "https://console.cloud.google.com/auth/audience",
    "https://console.cloud.google.com/auth/clients",
};

std::string format_duration(double s) {
    if (s < 0 || !std::isfinite(s)) return {};
    const auto t = static_cast<int64_t>(s);
    if (t >= 3600) return std::format("{}:{:02}:{:02}", t / 3600, (t / 60) % 60, t % 60);
    return std::format("{}:{:02}", t / 60, t % 60);
}

} // namespace
#endif

CloudController::CloudController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<ConfigStore> store,
                                 CloudControllerDeps deps)
    : ui_(std::move(ui)), store_(std::move(store)), deps_(std::move(deps)) {}

void CloudController::post(std::function<void(CloudController&)> fn) {
    slint::invoke_from_event_loop([weak = weak_from_this(), fn = std::move(fn)] {
        if (auto self = weak.lock()) fn(*self);
    });
}

#if !MPVX_HAS_CLOUD

std::shared_ptr<CloudController> CloudController::install(const slint::ComponentHandle<MainWindow>& ui,
                                                          std::shared_ptr<ConfigStore> store, CloudControllerDeps deps) {
    std::shared_ptr<CloudController> self(new CloudController(slint::ComponentWeakHandle(ui), std::move(store), std::move(deps)));
    ui->global<CloudUi>().set_available(false);
    ui->global<CloudUi>().set_enabled(false);
    return self;
}
void CloudController::apply_config(const Config&) {}
void CloudController::pick_drive_folder(std::function<void(std::string)> done) {
    if (done) done({});
}
std::pair<std::string, std::string> CloudController::describe_root(std::string_view) const {
    return {"Google Drive folder", "Not supported in this build"};
}
std::string CloudController::settings_summary() const { return "Not included in this build"; }
void CloudController::refresh_models() {}
bool CloudController::open_drive_link(const std::string&, std::function<void(std::string)>) { return false; }
void CloudController::wire(MainWindow&) {}
void CloudController::schedule_refresh() {}

#else

using namespace mpvx::cloud;

std::shared_ptr<CloudController> CloudController::install(const slint::ComponentHandle<MainWindow>& ui,
                                                          std::shared_ptr<CloudService> cloud,
                                                          std::shared_ptr<ConfigStore> store, CloudControllerDeps deps) {
    std::shared_ptr<CloudController> self(new CloudController(slint::ComponentWeakHandle(ui), std::move(store), std::move(deps)));
    self->cloud_ = std::move(cloud);
    std::weak_ptr<CloudController> weak = self;
    self->cloud_->set_on_changed([weak] {
        if (auto s = weak.lock()) s->schedule_refresh();
    });
    self->cloud_->set_on_library_changed([weak] {
        auto s = weak.lock();
        if (!s) return;
        s->post([](CloudController& c) {
            // At most one rescan per second while pages arrive (§6.3).
            if (c.library_refresh_pending_) return;
            const auto since = std::chrono::steady_clock::now() - c.last_library_refresh_;
            const auto delay = since > std::chrono::seconds(1) ? std::chrono::milliseconds(0)
                                                               : std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds(1) - since);
            c.library_refresh_pending_ = true;
            slint::Timer::single_shot(delay, [w = c.weak_from_this()] {
                auto locked = w.lock();
                if (!locked) return;
                locked->library_refresh_pending_ = false;
                locked->last_library_refresh_ = std::chrono::steady_clock::now();
                if (locked->deps_.library_changed) locked->deps_.library_changed();
                locked->schedule_refresh();
            });
        });
    });
    self->cloud_->set_on_transfer_finished([weak](const TransferView& v) {
        auto s = weak.lock();
        if (!s) return;
        s->post([v](CloudController& c) {
            const bool ok = v.state == TransferState::Done;
            const std::string body = ok ? std::format("Saved to {}", v.folder_name) : v.error_message;
            if (c.deps_.window_unfocused && c.deps_.window_unfocused() && c.deps_.desktop_notify) {
                c.deps_.desktop_notify(ok ? std::format("Saved \"{}\"", v.title) : std::format("Couldn't save \"{}\"", v.title), body);
            } else if (c.deps_.notify) {
                c.deps_.notify(ok ? std::format("Saved \"{}\" to Drive.", v.title) : std::format("Couldn't save \"{}\": {}", v.title, body));
            }
        });
    });
    if (auto locked = self->ui_.lock()) self->wire(**locked);
    self->refresh_models();
    self->sync_timer_.start(slint::TimerMode::Repeated, std::chrono::minutes(1), [weak] {
        if (auto s = weak.lock()) s->sync_tick();
    });
    return self;
}

// Background refresh (§6.4): every 5 minutes while the library is on screen. Accounts that went
// offline are checked every minute, whatever is on screen, because transfers wait for them too.
void CloudController::sync_tick() {
    constexpr int kLibrarySyncMinutes = 5;
    if (!store_->config().cloud.enabled) return;
    cloud_->recheck_offline();
    if (++sync_ticks_ < kLibrarySyncMinutes) return;
    auto ui = ui_.lock();
    if (!ui || (*ui)->window().is_minimized() || (*ui)->get_view_mode() != AppViewMode::Picker) return;
    sync_ticks_ = 0;
    cloud_->refresh(false);
}

void CloudController::schedule_refresh() {
    post([](CloudController& c) {
        if (c.refresh_pending_) return;
        c.refresh_pending_ = true;
        // Coalesce bursts (progress lines) to ~4 Hz (§7.10).
        slint::Timer::single_shot(std::chrono::milliseconds(250), [w = c.weak_from_this()] {
            if (auto self = w.lock()) {
                self->refresh_pending_ = false;
                self->refresh_models();
            }
        });
    });
}

void CloudController::apply_config(const Config& cfg) {
    CloudPrefs p;
    p.enabled = cfg.cloud.enabled;
    p.save_format = cfg.cloud.save_format;
    p.mp4_container = cfg.cloud.save_container == SaveContainer::Mp4;
    p.save_subtitles = cfg.cloud.save_subtitles;
    p.subtitle_languages = cfg.subtitles.languages;
    p.max_active_transfers = cfg.cloud.max_active_transfers;
    p.resume_transfers_on_start = cfg.cloud.resume_transfers_on_start;
    p.staging_dir = cfg.cloud.staging_dir;
    p.ytdlp_path = cfg.cloud.ytdlp_path;
    p.cookies_from_browser = cfg.cloud.cookies_from_browser == CookieBrowser::None
                                 ? std::string()
                                 : std::string(enum_name(cfg.cloud.cookies_from_browser));
    p.frame_thumbnails = cfg.cloud.frame_thumbnails;
    cloud_->set_prefs(std::move(p));
    if (auto ui = ui_.lock()) (*ui)->global<CloudUi>().set_enabled(cfg.cloud.enabled);
    refresh_models();
}

std::pair<std::string, std::string> CloudController::describe_root(std::string_view uri) const {
    return cloud_->describe_root(uri);
}

std::string CloudController::settings_summary() const {
    const auto accts = cloud_->accounts();
    const auto transfers = cloud_->transfers();
    const auto active = std::ranges::count_if(transfers, [](const TransferView& t) {
        return t.state == TransferState::Uploading || t.state == TransferState::Downloading || t.state == TransferState::Resolving;
    });
    std::string s = accts.empty() ? std::string("Not connected")
                    : accts.size() == 1 ? accts.front().email
                                        : std::format("{} accounts", accts.size());
    if (active > 0) s += std::format(" · {} transfer{}", active, active == 1 ? "" : "s");
    return s;
}

void CloudController::refresh_models() {
    auto ui = ui_.lock();
    if (!ui) return;
    auto& g = (*ui)->global<CloudUi>();
    g.set_available(true);

    const auto accts = cloud_->accounts();
    const auto def = cloud_->default_target();
    std::vector<CloudAccountRow> rows;
    for (const auto& a : accts) {
        CloudAccountRow r{};
        r.id = slint::SharedString(a.id);
        r.name = slint::SharedString(a.display_name);
        r.email = slint::SharedString(a.email);
        r.state_label = slint::SharedString(std::string(state_label(a.state)));
        r.state_kind = a.state == AccountState::Connected || a.state == AccountState::Refreshing ? 0
                       : a.state == AccountState::Offline                                       ? 1
                       : a.state == AccountState::NeedsSignIn                                   ? 2
                                                                                                : 3;
        r.detail = slint::SharedString(a.status_message);
        if (!a.can_read && a.state == AccountState::Connected) r.detail = "Read access not granted";
        if (a.quota_limit > 0) {
            r.storage = slint::SharedString(std::format("{} of {}", format_bytes(a.quota_usage), format_bytes(a.quota_limit)));
            r.storage_frac = static_cast<float>(static_cast<double>(a.quota_usage) / static_cast<double>(a.quota_limit));
        }
        if (!a.avatar_path.empty()) {
            r.avatar = slint::Image::load_from_path(slint::SharedString(a.avatar_path.string()));
            r.has_avatar = true;
        }
        r.can_write = a.can_write;
        r.full_scope = a.scopes == ScopeSet::Full;
        r.is_default = def && def->account == a.id;
        rows.push_back(std::move(r));
    }
    g.set_accounts(std::make_shared<slint::VectorModel<CloudAccountRow>>(std::move(rows)));

    // Library card: each connected account's Drive library folder (its first gdrive:// root).
    std::vector<LibraryFolderRow> folders;
    const auto& roots = store_->config().library.roots;
    for (const auto& a : accts) {
        if (a.state == AccountState::Removing) continue;
        LibraryFolderRow lf{};
        lf.account = slint::SharedString(a.id);
        lf.email = slint::SharedString(a.email);
        const std::string prefix = std::format("gdrive://{}/", a.id);
        for (const auto& r : roots) {
            if (r.starts_with(prefix)) {
                lf.name = slint::SharedString(cloud_->describe_root(r).first);
                break;
            }
        }
        folders.push_back(std::move(lf));
    }
    g.set_library_folders(std::make_shared<slint::VectorModel<LibraryFolderRow>>(std::move(folders)));
    setup_default_library(accts);

    std::vector<CloudClientRow> clients;
    for (const auto& c : cloud_->clients()) {
        const int n = static_cast<int>(std::ranges::count_if(accts, [&](const Account& a) { return a.client == c.id; }));
        std::string cid = c.client_id;
        if (cid.size() > 28) cid = cid.substr(0, 14) + "…" + cid.substr(cid.size() - 12);
        clients.push_back({slint::SharedString(c.id), slint::SharedString(c.label), slint::SharedString(cid), n});
    }
    if (g.get_signin_client() >= static_cast<int>(clients.size())) g.set_signin_client(0);
    g.set_clients(std::make_shared<slint::VectorModel<CloudClientRow>>(std::move(clients)));
    g.set_keyring_fallback(cloud_->keyring_fallback());
    g.set_signing_in(cloud_->signing_in());
    if (def) {
        const auto a = cloud_->account(def->account);
        g.set_default_target(slint::SharedString(std::format("{} · {}", def->folder_name.empty() ? "mpvx" : def->folder_name,
                                                             a ? a->email : def->account)));
    } else {
        g.set_default_target("");
    }
    const std::string v = cloud_->ytdlp_version();
    g.set_ytdlp_version(slint::SharedString(v.empty() ? std::string("yt-dlp: not found") : "yt-dlp " + v));
    const bool enabled = g.get_enabled();
    g.set_can_save(enabled && cloud_->can_save());
    const std::string cur = deps_.current_media_url ? deps_.current_media_url() : std::string();
    g.set_can_save_current(enabled && cloud_->can_save() && (cur.starts_with("http://") || cur.starts_with("https://")));

    // Reconnect banner (§6.7): the first Drive root whose account needs to sign in.
    std::string reconnect_email;
    std::string reconnect_acct;
    if (deps_.roots_needing_sign_in) {
        for (const auto& [email, root] : deps_.roots_needing_sign_in()) {
            if (auto u = parse_cloud_uri(root)) {
                reconnect_acct = u->account;
                reconnect_email = email.empty() ? std::string("A Google account") : email;
                break;
            }
        }
    }
    g.set_reconnect_email(slint::SharedString(reconnect_email));
    g.set_reconnect_account(slint::SharedString(reconnect_acct));

    // Transfers (§7.12)
    std::vector<TransferRow> trows;
    int active = 0;
    uint64_t sum_total = 0;
    uint64_t sum_done = 0;
    for (const auto& t : cloud_->transfers()) {
        TransferRow r{};
        r.id = slint::SharedString(t.id);
        r.title = slint::SharedString(t.title);
        r.target = slint::SharedString(std::format("{} · {}", t.folder_name, t.account_email));
        const bool running = t.state == TransferState::Resolving || t.state == TransferState::Downloading ||
                             t.state == TransferState::Uploading || t.state == TransferState::Queued;
        r.active = running;
        r.staged = t.kind == TransferKind::Staged;
        std::string state;
        std::string line;
        auto progress = [&](std::string_view verb) {
            std::string s = t.total_bytes > 0 ? std::format("{} {} of {}", verb, format_bytes(t.done_bytes), format_bytes(t.total_bytes))
                                              : std::format("{} {}", verb, format_bytes(t.done_bytes));
            if (t.speed_bps > 0) s += std::format(" · {}/s", format_bytes(static_cast<uint64_t>(t.speed_bps)));
            if (t.eta_s >= 0) s += std::format(" · {} left", format_duration(t.eta_s));
            return s;
        };
        switch (t.state) {
            case TransferState::Queued: state = "queued"; line = t.error_message.empty() ? "Waiting…" : "Retrying soon: " + t.error_message; break;
            case TransferState::Resolving: state = "resolving"; line = "Looking up the video…"; break;
            case TransferState::Downloading: state = "downloading"; line = progress("Downloading"); break;
            case TransferState::Uploading: state = "uploading"; line = progress("Uploading"); break;
            case TransferState::Paused: state = "paused"; line = t.error_message.empty() ? "Paused" : t.error_message; break;
            case TransferState::Failed: state = "failed"; line = t.error_message; break;
            case TransferState::Done: state = "done"; line = "Saved"; break;
            case TransferState::Cancelled: state = "cancelled"; line = "Cancelled"; break;
        }
        r.state = slint::SharedString(state);
        r.status_line = slint::SharedString(line);
        const float frac = t.total_bytes > 0 ? static_cast<float>(static_cast<double>(t.done_bytes) / static_cast<double>(t.total_bytes)) : 0.f;
        if (t.state == TransferState::Done) {
            r.prepare_frac = 1.f;
            r.upload_frac = 1.f;
        } else if (t.preparing) {
            r.prepare_frac = frac;
        } else {
            r.prepare_frac = r.staged && (t.state == TransferState::Uploading) ? 1.f : 0.f;
            r.upload_frac = t.state == TransferState::Uploading || t.state == TransferState::Paused ? frac : 0.f;
        }
        r.diagnostic = slint::SharedString(t.diagnostic);
        if (running) {
            ++active;
            sum_total += t.total_bytes;
            sum_done += t.done_bytes;
        }
        trows.push_back(std::move(r));
    }
    g.set_transfers(std::make_shared<slint::VectorModel<TransferRow>>(std::move(trows)));
    g.set_transfers_active(active);
    g.set_transfers_progress(sum_total > 0 ? static_cast<float>(static_cast<double>(sum_done) / static_cast<double>(sum_total)) : 0.f);
    g.set_transfers_read_only(cloud_->transfers_read_only());
    if (g.get_save_open()) push_save_target();
}

void CloudController::wire(MainWindow& ui) {
    auto& g = ui.global<CloudUi>();
    std::weak_ptr<CloudController> weak = weak_from_this();
    auto with = [weak](auto fn) {
        return [weak, fn](auto&&... args) {
            if (auto self = weak.lock()) fn(*self, std::forward<decltype(args)>(args)...);
        };
    };
    auto set_message = [weak](std::string msg, bool error) {
        if (auto s = weak.lock()) {
            s->post([msg = std::move(msg), error](CloudController& c) {
                if (auto locked_ui = c.ui_.lock()) {
                    (*locked_ui)->global<CloudUi>().set_message(slint::SharedString(msg));
                    (*locked_ui)->global<CloudUi>().set_message_error(error);
                }
            });
        }
    };

    g.on_open_console_step(with([](CloudController& c, int step) {
        if (step >= 1 && step <= 5 && c.deps_.open_url) c.deps_.open_url(kConsoleUrls[step - 1]);
    }));
    g.on_import_client(with([set_message](CloudController& c) {
        if (!c.deps_.pick_json_file) return;
        c.deps_.pick_json_file([w = c.weak_from_this(), set_message](DialogResult r) {
            auto self = w.lock();
            if (!self || r.status != DialogStatus::Selected) return;
            std::ifstream in(r.path, std::ios::binary);
            std::string data(64 * 1024, '\0');
            in.read(data.data(), static_cast<std::streamsize>(data.size()));
            data.resize(static_cast<std::size_t>(in.gcount()));
            self->cloud_->import_client(std::move(data), [set_message](Result<std::string> res) {
                if (res) {
                    set_message("OAuth client imported. Add your Google account to continue.", false);
                } else {
                    set_message(res.error().message, true);
                }
            });
        });
    }));
    g.on_add_client_manual(with([set_message](CloudController& c, slint::SharedString id, slint::SharedString secret) {
        c.cloud_->add_client(std::string(id), std::string(secret), "Google Cloud project", [set_message](Result<std::string> res) {
            set_message(res ? std::string("OAuth client added.") : res.error().message, !res);
        });
        if (auto locked_ui = c.ui_.lock()) (*locked_ui)->global<CloudUi>().set_manual_open(false);
    }));
    g.on_add_account(with([set_message](CloudController& c) {
        auto clients = c.cloud_->clients();
        if (clients.empty()) return;
        int idx = 0;
        if (auto locked_ui = c.ui_.lock()) idx = (*locked_ui)->global<CloudUi>().get_signin_client();
        idx = std::clamp(idx, 0, static_cast<int>(clients.size()) - 1);
        set_message("", false);
        c.cloud_->sign_in(clients[static_cast<std::size_t>(idx)].id, std::nullopt, ScopeSet::ReadAndAppFiles,
                          [set_message](Result<Account> res) {
                              if (res) {
                                  set_message(std::format("Connected {}.", res->email), false);
                              } else if (res.error().code != ErrorCode::Cancelled) {
                                  set_message(res.error().message, true);
                              }
                          });
        c.refresh_models();
    }));
    g.on_cancel_sign_in(with([](CloudController& c) { c.cloud_->cancel_sign_in(); }));
    g.on_account_action(with([set_message](CloudController& c, slint::SharedString id_s, slint::SharedString verb_s) {
        const std::string id(id_s);
        const std::string verb(verb_s);
        const auto a = c.cloud_->account(id);
        auto locked_ui = c.ui_.lock();
        if (!a || !locked_ui) return;
        auto& cloud_ui = (*locked_ui)->global<CloudUi>();
        if (verb == "reconnect" || verb == "full") {
            c.cloud_->sign_in(a->client, id, verb == "full" ? ScopeSet::Full : a->scopes, [set_message](Result<Account> res) {
                if (res) {
                    set_message(std::format("Connected {}.", res->email), false);
                } else if (res.error().code != ErrorCode::Cancelled) {
                    set_message(res.error().message, true);
                }
            });
        } else if (verb == "default") {
            c.cloud_->set_default_target(SaveTarget{id, a->mpvx_folder_id, "mpvx"});
        } else if (verb == "remove") {
            cloud_ui.set_confirm_remove_id(slint::SharedString(id));
            cloud_ui.set_confirm_remove_text(slint::SharedString(std::format(
                "Remove {}? Its library folders and paused transfers are removed too. Nothing in your Drive is changed.", a->email)));
        } else if (verb == "remove-cancel") {
            cloud_ui.set_confirm_remove_text("");
        } else if (verb == "remove-confirmed") {
            cloud_ui.set_confirm_remove_text("");
            // Its library roots go from config.toml too (§4.5 step 3).
            if (auto fid = find_config_field("library", "roots")) {
                auto roots = c.store_->config().library.roots;
                const std::string prefix = std::format("gdrive://{}/", id);
                if (std::erase_if(roots, [&](const std::string& r) { return r.starts_with(prefix); }) > 0) {
                    (void)c.store_->set(*fid, roots);
                }
            }
            c.cloud_->remove_account(id, [set_message, email = a->email](Result<void>) {
                set_message(std::format("Removed {}.", email), false);
            });
        }
        c.refresh_models();
    }));
    g.on_client_action(with([set_message](CloudController& c, slint::SharedString id_s, slint::SharedString verb_s, slint::SharedString text) {
        const std::string id(id_s);
        const std::string verb(verb_s);
        if (verb == "rename") {
            c.cloud_->rename_client(id, std::string(text));
        } else if (verb == "remove") {
            c.cloud_->remove_client(id, [set_message](Result<void> r) {
                if (!r) set_message(r.error().message, true);
            });
        } else if (verb == "replace") {
            if (auto locked_ui = c.ui_.lock()) (*locked_ui)->global<CloudUi>().invoke_import_client();
        }
    }));
    g.on_refresh_now(with([](CloudController& c) { c.cloud_->refresh(true); }));
    g.on_change_library_folder(with([](CloudController& c, slint::SharedString acct_s) {
        const std::string acct(acct_s);
        c.open_browser(
            BrowserMode::AddRoot,
            [w = c.weak_from_this(), acct](std::string uri, std::string, std::string, std::string chosen) {
                auto self = w.lock();
                if (!self || uri.empty()) return;
                self->set_library_folder(chosen.empty() ? acct : chosen, uri);
            },
            acct);
    }));
    g.on_change_default_target(with([](CloudController& c) {
        c.open_browser(BrowserMode::SaveTarget, [w = c.weak_from_this()](std::string, std::string folder_id, std::string name, std::string acct) {
            if (auto self = w.lock(); self && !acct.empty()) self->cloud_->set_default_target(SaveTarget{acct, folder_id, name});
        });
    }));
    g.on_reconnect(with([](CloudController& c, slint::SharedString acct) {
        if (auto locked_ui = c.ui_.lock()) (*locked_ui)->global<CloudUi>().invoke_account_action(acct, "reconnect");
    }));

    // --- Browser ---
    g.on_browser_select_account(with([](CloudController& c, int i) {
        if (i == static_cast<int>(c.browser_.accounts.size())) {  // "Add account…"
            if (auto locked_ui = c.ui_.lock()) (*locked_ui)->global<CloudUi>().invoke_add_account();
            return;
        }
        if (i < 0 || i >= static_cast<int>(c.browser_.accounts.size())) return;
        c.browser_.account = i;
        c.browser_.places.clear();  // shared drives differ per account
        c.browser_.place = 0;
        c.browser_.stack.clear();
        c.browser_load();
    }));
    g.on_browser_select_place(with([](CloudController& c, int i) {
        if (i < 0 || i >= static_cast<int>(c.browser_.places.size())) return;
        c.browser_.place = i;
        c.browser_.stack.clear();
        c.browser_load();
    }));
    g.on_browser_open_folder(with([](CloudController& c, int i) {
        if (i < 0 || i >= static_cast<int>(c.browser_.folders.size())) return;
        const auto& f = c.browser_.folders[static_cast<std::size_t>(i)];
        c.browser_.stack.push_back({f.id, f.name, f.writable});
        c.browser_load();
    }));
    g.on_browser_crumb(with([](CloudController& c, int i) {
        // Crumb 0 is the place root; crumb k is stack[k-1].
        if (i < 0) return;
        c.browser_.stack.resize(std::min<std::size_t>(c.browser_.stack.size(), static_cast<std::size_t>(i)));
        c.browser_load();
    }));
    g.on_browser_up(with([](CloudController& c) {
        if (c.browser_.stack.empty()) return;
        c.browser_.stack.pop_back();
        c.browser_load();
    }));
    g.on_browser_new_folder(with([](CloudController& c, slint::SharedString name) {
        if (c.browser_.accounts.empty() || c.browser_.places.empty()) return;
        const std::string acct = c.browser_.accounts[static_cast<std::size_t>(c.browser_.account)];
        const std::string parent = c.browser_.stack.empty() ? c.browser_.places[static_cast<std::size_t>(c.browser_.place)].key
                                                            : c.browser_.stack.back().id;
        c.cloud_->create_folder(acct, parent, std::string(name), [w = c.weak_from_this()](Result<FolderEntry> r) {
            if (auto self = w.lock()) {
                self->post([r = std::move(r)](CloudController& cc) {
                    if (!r) {
                        cc.browser_.error = r.error().message;
                        cc.browser_push_models();
                        return;
                    }
                    cc.browser_.stack.push_back({r->id, r->name, true});  // mpvx-owned: writable (§7.8)
                    cc.browser_load();
                });
            }
        });
    }));
    g.on_browser_confirm(with([](CloudController& c) { c.browser_finish(true); }));
    g.on_browser_cancel(with([](CloudController& c) { c.browser_finish(false); }));
    g.on_browser_allow_full(with([](CloudController& c) {
        if (c.browser_.accounts.empty()) return;
        const std::string acct = c.browser_.accounts[static_cast<std::size_t>(c.browser_.account)];
        if (auto locked_ui = c.ui_.lock()) (*locked_ui)->global<CloudUi>().invoke_account_action(slint::SharedString(acct), "full");
    }));

    // --- Save ---
    g.on_save_submit(with([](CloudController& c) { c.save_submit(); }));
    g.on_save_change_target(with([](CloudController& c) {
        c.open_browser(BrowserMode::SaveTarget, [w = c.weak_from_this()](std::string, std::string folder_id, std::string name, std::string acct) {
            if (auto self = w.lock(); self && !acct.empty()) {
                self->save_.target = SaveTarget{acct, folder_id, name};
                self->push_save_target();
            }
        });
    }));
    g.on_save_toggle_entry(with([](CloudController& c, int i) {
        if (i < 0 || i >= static_cast<int>(c.save_.playlist_selected.size())) return;
        c.save_.playlist_selected[static_cast<std::size_t>(i)] = !c.save_.playlist_selected[static_cast<std::size_t>(i)];
        if (auto locked_ui = c.ui_.lock()) {
            std::vector<PlaylistEntryRow> rows;
            for (std::size_t k = 0; k < c.save_.playlist_titles.size(); ++k) {
                rows.push_back({slint::SharedString(c.save_.playlist_titles[k]), c.save_.playlist_selected[k]});
            }
            (*locked_ui)->global<CloudUi>().set_save_playlist(std::make_shared<slint::VectorModel<PlaylistEntryRow>>(std::move(rows)));
        }
    }));
    g.on_save_duplicate_choice(with([](CloudController& c, slint::SharedString choice) {
        auto locked_ui = c.ui_.lock();
        if (!locked_ui) return;
        auto& cloud_ui = (*locked_ui)->global<CloudUi>();
        cloud_ui.set_save_duplicate(false);
        if (choice == "open") {
            if (c.deps_.open_url && !c.save_.duplicate_link.empty()) c.deps_.open_url(c.save_.duplicate_link);
            cloud_ui.set_save_open(false);
        } else if (choice == "another") {
            c.save_queue(/*allow_duplicate=*/true);
        }
    }));
    g.on_save_cancel(with([](CloudController& c) {
        ++c.save_serial_;  // late replies are ignored
        if (auto locked_ui = c.ui_.lock()) (*locked_ui)->global<CloudUi>().set_save_open(false);
    }));
    g.on_save_current(with([](CloudController& c) { c.save_current(); }));
    g.on_open_save_dialog(with([](CloudController& c) {
        auto locked_ui = c.ui_.lock();
        if (!locked_ui) return;
        auto& cloud_ui = (*locked_ui)->global<CloudUi>();
        ++c.save_serial_;
        c.save_ = Save{};
        cloud_ui.set_save_url("");
        cloud_ui.set_save_duplicate(false);
        cloud_ui.set_save_status("");
        cloud_ui.set_save_busy(false);
        cloud_ui.set_save_playlist(std::make_shared<slint::VectorModel<PlaylistEntryRow>>());
        c.push_save_target();
        cloud_ui.set_save_open(true);
    }));

    // --- Transfers ---
    g.on_transfer_action(with([](CloudController& c, slint::SharedString id_s, slint::SharedString verb_s) {
        const std::string id(id_s);
        const std::string verb(verb_s);
        if (verb == "pause") c.cloud_->pause_transfer(id);
        else if (verb == "resume") c.cloud_->resume_transfer(id);
        else if (verb == "cancel") c.cloud_->cancel_transfer(id);
        else if (verb == "retry") c.cloud_->retry_transfer(id);
        else if (verb == "remove") c.cloud_->remove_transfer(id);
        else if (verb == "play" || verb == "open") {
            for (const auto& t : c.cloud_->transfers()) {
                if (t.id != id || t.drive_file_id.empty()) continue;
                const std::string uri = format_cloud_uri({CloudUriKind::File, t.account, t.drive_file_id});
                if (verb == "play" && c.deps_.play) {
                    if (auto locked_ui = c.ui_.lock()) (*locked_ui)->global<CloudUi>().set_transfers_open(false);
                    c.deps_.play(uri);
                }
                if (verb == "open" && c.deps_.open_url) {
                    c.deps_.open_url(t.web_view_link.empty() ? c.cloud_->web_view_link(uri) : t.web_view_link);
                }
            }
        }
        c.refresh_models();
    }));

    // Save dialog opened from a menu: fill the target.
    g.set_save_into_folder(true);
}

// --- Browser ------------------------------------------------------------------------------------

void CloudController::setup_default_library(const std::vector<Account>& accounts) {
    for (const auto& a : accounts) {
        // Creating the folder needs write access (drive.file): a read-only account has no default folder.
        if (a.library_setup_done || a.state != AccountState::Connected || !a.can_write) continue;
        if (auto it = library_setup_retry_after_.find(a.id);
            it != library_setup_retry_after_.end() && std::chrono::steady_clock::now() < it->second) {
            continue;  // failed recently: refreshes come often, don't hammer Drive
        }
        if (!library_setup_pending_.insert(a.id).second) continue;  // already creating it
        cloud_->ensure_mpvx_folder(a.id, [w = weak_from_this(), id = a.id](Result<std::string> r) {
            auto self = w.lock();
            if (!self) return;
            self->post([id, r = std::move(r)](CloudController& c) {
                c.library_setup_pending_.erase(id);
                if (!r) {
                    if (r.error().code == ErrorCode::Http && r.error().http_status == 403) {
                        c.cloud_->mark_library_setup(id);  // not allowed to create it: never will be
                    } else {
                        c.library_setup_retry_after_[id] = std::chrono::steady_clock::now() + std::chrono::minutes(10);
                    }
                    return;
                }
                const auto acct = c.cloud_->account(id);
                if (!acct || acct->state != AccountState::Connected) return;  // retried on the next refresh
                c.library_setup_retry_after_.erase(id);
                c.cloud_->mark_library_setup(id);
                const std::string uri = format_cloud_uri({CloudUriKind::Folder, id, *r});
                const std::string prefix = std::format("gdrive://{}/", id);
                const auto& roots = c.store_->config().library.roots;
                // An account that already has Drive folders in the library keeps them as they are.
                if (std::ranges::none_of(roots, [&](const std::string& x) { return x.starts_with(prefix); })) {
                    c.set_library_folder(id, uri);
                }
            });
        });
    }
}

void CloudController::set_library_folder(const std::string& account, const std::string& uri) {
    const auto fid = find_config_field("library", "roots");
    if (!fid) return;
    auto roots = store_->config().library.roots;
    if (roots.empty() && deps_.default_library_root) {
        // The empty list means "XDG Videos"; keep it once the list stops being empty.
        if (const auto def = deps_.default_library_root(); !def.empty()) roots.push_back(def.string());
    }
    const std::string prefix = std::format("gdrive://{}/", account);
    auto it = std::ranges::find_if(roots, [&](const std::string& r) { return r.starts_with(prefix); });
    if (std::ranges::find(roots, uri) != roots.end()) {
        if (it != roots.end() && *it != uri) roots.erase(it);  // the chosen folder is already listed
    } else if (it != roots.end()) {
        *it = uri;  // same place in the list
    } else {
        roots.push_back(uri);
    }
    (void)store_->set(*fid, roots);
    refresh_models();
}

void CloudController::open_browser(BrowserMode mode,
                                   std::function<void(std::string, std::string, std::string, std::string)> done,
                                   const std::string& preselect_account) {
    auto ui = ui_.lock();
    if (!ui) return;
    browser_ = Browser{};
    ++browser_serial_;
    ++places_serial_;
    browser_.mode = mode;
    browser_.done = std::move(done);
    for (const auto& a : cloud_->accounts()) {
        if (a.state != AccountState::Connected) continue;
        // drive.file alone still reaches the folders mpvx created.
        if (mode == BrowserMode::AddRoot ? !(a.can_read || a.can_write) : !a.can_write) continue;
        browser_.accounts.push_back(a.id);
    }
    // Start with the requested account, else the default target's.
    std::string start = preselect_account;
    if (start.empty()) {
        if (const auto def = cloud_->default_target()) start = def->account;
    }
    for (std::size_t i = 0; i < browser_.accounts.size(); ++i) {
        if (browser_.accounts[i] == start) browser_.account = static_cast<int>(i);
    }
    auto& g = (*ui)->global<CloudUi>();
    g.set_browser_save_mode(mode == BrowserMode::SaveTarget);
    g.set_browser_open(true);
    browser_load();
}

void CloudController::browser_push_models() {
    auto ui = ui_.lock();
    if (!ui) return;
    auto& g = (*ui)->global<CloudUi>();
    std::vector<slint::SharedString> accts;
    for (const auto& id : browser_.accounts) {
        const auto a = cloud_->account(id);
        accts.emplace_back(a ? a->email : id);
    }
    accts.emplace_back("Add account…");
    g.set_browser_accounts(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(accts)));
    g.set_browser_account_index(browser_.account);
    std::vector<BrowserPlaceRow> places;
    for (const auto& p : browser_.places) places.push_back({slint::SharedString(p.key), slint::SharedString(p.name)});
    g.set_browser_places(std::make_shared<slint::VectorModel<BrowserPlaceRow>>(std::move(places)));
    g.set_browser_place_index(browser_.place);
    std::vector<BrowserFolderRow> folders;
    for (const auto& f : browser_.folders) folders.push_back({slint::SharedString(f.id), slint::SharedString(f.name), f.writable});
    g.set_browser_folders(std::make_shared<slint::VectorModel<BrowserFolderRow>>(std::move(folders)));
    std::vector<slint::SharedString> crumbs;
    if (!browser_.places.empty()) crumbs.emplace_back(browser_.places[static_cast<std::size_t>(browser_.place)].name);
    for (const auto& s : browser_.stack) crumbs.emplace_back(s.name);
    g.set_browser_crumbs(std::make_shared<slint::VectorModel<slint::SharedString>>(crumbs));
    g.set_browser_loading(browser_.loading);
    g.set_browser_error(slint::SharedString(browser_.accounts.empty() ? std::string("Connect a Google account first.") : browser_.error));
    g.set_browser_current_name(crumbs.empty() ? slint::SharedString() : crumbs.back());
    bool writable = true;
    if (browser_.mode == BrowserMode::SaveTarget && !browser_.accounts.empty()) {
        const auto a = cloud_->account(browser_.accounts[static_cast<std::size_t>(browser_.account)]);
        const bool full = a && a->scopes == ScopeSet::Full;
        // drive.file may only add files to folders mpvx created (P0-V6 pending, §7.8).
        writable = full || (!browser_.stack.empty() && browser_.stack.back().writable);
        if (browser_.places.empty() || browser_.places[static_cast<std::size_t>(browser_.place)].key == "shared-with-me") {
            writable = writable && !browser_.stack.empty();
        }
    }
    g.set_browser_current_writable(writable);
    g.set_browser_selected(-1);
}

void CloudController::browser_load() {
    if (browser_.accounts.empty()) {
        browser_push_models();
        return;
    }
    const std::string acct = browser_.accounts[static_cast<std::size_t>(browser_.account)];
    if (browser_.places.empty()) {
        browser_.places = {{"root", "My Drive"}};
        if (browser_.mode == BrowserMode::AddRoot) browser_.places.push_back({"shared-with-me", "Shared with me"});
        cloud_->list_shared_drives(acct, [w = weak_from_this(), serial = ++places_serial_](Result<std::vector<SharedDrive>> r) {
            auto self = w.lock();
            if (!self || !r) return;
            self->post([serial, drives = std::move(*r)](CloudController& c) {
                if (serial != c.places_serial_) return;  // reopened or another account meanwhile
                for (const auto& d : drives) c.browser_.places.push_back({"drive:" + d.id, d.name + " (Shared drive)"});
                c.browser_push_models();
            });
        });
    }
    const std::string parent = browser_.stack.empty() ? browser_.places[static_cast<std::size_t>(browser_.place)].key
                                                      : browser_.stack.back().id;
    browser_.loading = true;
    browser_.error.clear();
    browser_.folders.clear();
    const uint64_t serial = ++browser_serial_;
    browser_push_models();
    cloud_->list_folders(acct, parent, [w = weak_from_this(), serial](Result<std::vector<FolderEntry>> r) {
        if (auto self = w.lock()) {
            self->post([serial, r = std::move(r)](CloudController& c) mutable {
                if (serial != c.browser_serial_) return;  // a newer navigation won
                c.browser_.loading = false;
                if (r) {
                    c.browser_.folders = std::move(*r);
                } else {
                    c.browser_.error = r.error().message;
                }
                c.browser_push_models();
            });
        }
    });
}

void CloudController::browser_finish(bool confirmed) {
    auto ui = ui_.lock();
    if (ui) (*ui)->global<CloudUi>().set_browser_open(false);
    auto done = std::move(browser_.done);
    browser_.done = nullptr;
    if (!done) return;
    if (!confirmed || browser_.accounts.empty()) {
        done({}, {}, {}, {});
        return;
    }
    const std::string acct = browser_.accounts[static_cast<std::size_t>(browser_.account)];
    const auto& place = browser_.places[static_cast<std::size_t>(browser_.place)];
    std::string uri;
    std::string folder_id;
    std::string name;
    if (!browser_.stack.empty()) {
        folder_id = browser_.stack.back().id;
        name = browser_.stack.back().name;
        uri = format_cloud_uri({CloudUriKind::Folder, acct, folder_id});
    } else if (place.key == "root") {
        uri = format_cloud_uri({CloudUriKind::Root, acct, {}});
        folder_id = "root";
        name = "My Drive";
    } else if (place.key == "shared-with-me") {
        uri = format_cloud_uri({CloudUriKind::SharedWithMe, acct, {}});
        name = "Shared with me";
    } else if (place.key.starts_with("drive:")) {
        folder_id = place.key.substr(6);
        uri = format_cloud_uri({CloudUriKind::Drive, acct, folder_id});
        name = place.name;
    }
    done(uri, folder_id, name, acct);
}

void CloudController::pick_drive_folder(std::function<void(std::string)> done) {
    open_browser(BrowserMode::AddRoot, [done = std::move(done)](std::string uri, std::string, std::string, std::string) {
        if (done) done(std::move(uri));
    });
}

// --- Save ---------------------------------------------------------------------------------------

void CloudController::push_save_target() {
    auto ui = ui_.lock();
    if (!ui) return;
    auto& g = (*ui)->global<CloudUi>();
    if (save_.target.account.empty()) {
        if (auto def = cloud_->default_target()) save_.target = *def;
        if (save_.target.account.empty()) {
            for (const auto& a : cloud_->accounts()) {
                if (a.state == AccountState::Connected && a.can_write) {
                    save_.target = SaveTarget{a.id, a.mpvx_folder_id, "mpvx"};
                    break;
                }
            }
        }
    }
    const auto a = cloud_->account(save_.target.account);
    g.set_save_target(slint::SharedString(a ? std::format("{} · {}", save_.target.folder_name.empty() ? "mpvx" : save_.target.folder_name, a->email)
                                            : std::string("No account can save")));
    std::string note;
    if (cloud_->ytdlp_version().empty()) {
        note = "yt-dlp not found. Install it to save videos from websites; Google Drive links still work.";
    } else if (!cloud_->ffmpeg_available()) {
        note = "Install ffmpeg to save the highest quality.";
    }
    g.set_save_note(slint::SharedString(note));
}

void CloudController::save_submit() {
    auto ui = ui_.lock();
    if (!ui) return;
    auto& g = (*ui)->global<CloudUi>();
    const std::string url(g.get_save_url());
    if (url.empty()) return;
    push_save_target();
    if (save_.target.account.empty()) {
        g.set_save_status("Connect a Google account that can save to Drive.");
        g.set_save_status_error(true);
        return;
    }
    // Playlist already previewed: queue the selected entries.
    if (!save_.playlist_titles.empty()) {
        save_queue(false);
        return;
    }
    g.set_save_busy(true);
    g.set_save_status("");
    const uint64_t serial = ++save_serial_;
    cloud_->preview_playlist(url, [w = weak_from_this(), serial, url](Result<std::optional<PlaylistPreview>> r) {
        auto self = w.lock();
        if (!self) return;
        self->post([serial, url, r = std::move(r)](CloudController& c) {
            if (serial != c.save_serial_) return;
            auto locked_ui = c.ui_.lock();
            if (!locked_ui) return;
            auto& cloud_ui = (*locked_ui)->global<CloudUi>();
            if (r && *r) {
                cloud_ui.set_save_busy(false);
                c.save_.playlist_title = (*r)->title;
                c.save_.playlist_titles = (*r)->entries;
                c.save_.playlist_selected.assign(c.save_.playlist_titles.size(), true);
                std::vector<PlaylistEntryRow> rows;
                for (const auto& t : c.save_.playlist_titles) rows.push_back({slint::SharedString(t), true});
                cloud_ui.set_save_playlist(std::make_shared<slint::VectorModel<PlaylistEntryRow>>(std::move(rows)));
                cloud_ui.set_save_playlist_title(slint::SharedString(c.save_.playlist_title));
                return;
            }
            // Single video or Drive link: dedupe first (§7.8).
            SaveRequest req;
            req.url = url;
            req.target = c.save_.target;
            req.ytdl_json = c.save_.ytdl_json;
            req.format = c.save_.format;
            c.cloud_->check_duplicate(req, [w2 = c.weak_from_this(), serial](Result<std::optional<DuplicateInfo>> d) {
                auto self2 = w2.lock();
                if (!self2) return;
                self2->post([serial, d = std::move(d)](CloudController& cc) {
                    if (serial != cc.save_serial_) return;
                    auto ui2 = cc.ui_.lock();
                    if (!ui2) return;
                    auto& g2 = (*ui2)->global<CloudUi>();
                    g2.set_save_busy(false);
                    if (!d) {
                        g2.set_save_status(slint::SharedString(d.error().message));
                        g2.set_save_status_error(true);
                        g2.set_save_open(true);
                        return;
                    }
                    if (*d) {
                        cc.save_.duplicate_link = (*d)->web_view_link;
                        std::string when;
                        if ((*d)->created_at > 0) {
                            const std::time_t t = static_cast<std::time_t>((*d)->created_at);
                            char buf[32];
                            std::strftime(buf, sizeof(buf), "%e %b %Y", std::localtime(&t));
                            when = std::format(" (saved {})", buf);
                        }
                        g2.set_save_duplicate_text(slint::SharedString(std::format("Already in {}{}.", (*d)->folder_name, when)));
                        g2.set_save_duplicate(true);
                        g2.set_save_open(true);
                        return;
                    }
                    cc.save_queue(false);
                });
            });
        });
    });
}

void CloudController::save_queue(bool allow_duplicate) {
    auto ui = ui_.lock();
    if (!ui) return;
    auto& g = (*ui)->global<CloudUi>();
    SaveRequest req;
    req.url = std::string(g.get_save_url());
    req.target = save_.target;
    req.ytdl_json = save_.ytdl_json;
    req.format = save_.format;
    req.allow_duplicate = allow_duplicate;
    req.into_playlist_folder = g.get_save_into_folder();
    for (std::size_t i = 0; i < save_.playlist_selected.size(); ++i) {
        if (save_.playlist_selected[i]) req.playlist_entries.push_back(static_cast<int>(i));
    }
    if (!save_.playlist_selected.empty() && req.playlist_entries.empty()) {
        g.set_save_status("Select at least one video.");
        g.set_save_status_error(true);
        return;
    }
    g.set_save_busy(true);
    cloud_->save(std::move(req), [w = weak_from_this(), serial = save_serial_](Result<std::vector<std::string>> r) {
        if (auto self = w.lock()) {
            self->post([serial, r = std::move(r)](CloudController& c) {
                auto locked_ui = c.ui_.lock();
                if (!locked_ui) return;
                if (serial != c.save_serial_) {  // the dialog now belongs to another save
                    if (c.deps_.notify) c.deps_.notify(r ? std::string("Saving to Drive…") : r.error().message);
                    c.refresh_models();
                    return;
                }
                auto& cloud_ui = (*locked_ui)->global<CloudUi>();
                cloud_ui.set_save_busy(false);
                if (!r) {
                    cloud_ui.set_save_status(slint::SharedString(r.error().message));
                    cloud_ui.set_save_status_error(true);
                    cloud_ui.set_save_open(true);
                    return;
                }
                cloud_ui.set_save_open(false);
                c.save_ = Save{};
                cloud_ui.set_save_playlist(std::make_shared<slint::VectorModel<PlaylistEntryRow>>());
                cloud_ui.set_save_status("");
                if (c.deps_.notify) {
                    c.deps_.notify(r->size() == 1 ? std::string("Saving to Drive…") : std::format("Saving {} videos to Drive…", r->size()));
                }
                c.refresh_models();
            });
        }
    });
}

void CloudController::save_current() {
    auto ui = ui_.lock();
    if (!ui) return;
    auto& g = (*ui)->global<CloudUi>();
    const std::string url = deps_.current_media_url ? deps_.current_media_url() : std::string();
    if (url.empty()) return;
    ++save_serial_;
    save_ = Save{};
    // Exactly what is playing: mpv's own yt-dlp result and format choice (§7.2, §7.3).
    save_.ytdl_json = deps_.current_ytdl_json ? deps_.current_ytdl_json() : std::string();
    save_.format = deps_.current_ytdl_format ? deps_.current_ytdl_format() : std::string();
    g.set_save_url(slint::SharedString(url));
    g.set_save_duplicate(false);
    g.set_save_status("");
    g.set_save_playlist(std::make_shared<slint::VectorModel<PlaylistEntryRow>>());
    push_save_target();
    save_submit();  // the dialog opens only for a duplicate or an error
}

bool CloudController::open_drive_link(const std::string& url, std::function<void(std::string)> on_error) {
    if (!url.starts_with("https://drive.google.com/") && !url.starts_with("https://docs.google.com/") &&
        !url.starts_with("http://drive.google.com/")) {
        return false;
    }
    cloud_->resolve_drive_link(url, [w = weak_from_this(), on_error = std::move(on_error)](Result<CloudUri> r) {
        if (auto self = w.lock()) {
            self->post([r = std::move(r), on_error](CloudController& c) {
                if (!r) {
                    if (on_error) on_error(r.error().message);
                    return;
                }
                if (r->kind == CloudUriKind::Folder) {
                    // A folder link offers "Add as library folder" (§5.7).
                    if (auto fid = find_config_field("library", "roots")) {
                        auto roots = c.store_->config().library.roots;
                        const std::string uri = format_cloud_uri(*r);
                        if (!library_root_container(roots, uri)) {
                            roots.push_back(uri);
                            (void)c.store_->set(*fid, roots);
                            if (c.deps_.notify) c.deps_.notify("Added the Drive folder to your library.");
                        } else if (c.deps_.notify) {
                            c.deps_.notify("This Drive folder is already in your library.");
                        }
                    }
                    return;
                }
                if (c.deps_.play) c.deps_.play(format_cloud_uri(*r));
            });
        }
    });
    return true;
}

#endif

} // namespace mpvx::app
