#include "gdrive/page.hpp"

#include "cloud/json.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <string_view>
#include <utility>

namespace mpvx::gdrive {

namespace proto = plugin::wire;
using cloud::Account;
using cloud::AccountState;

namespace {

using Args = std::map<std::string, std::string>;

[[nodiscard]] proto::PageAction action(std::string label, std::string command, const Args& args = {}, bool danger = false) {
    proto::PageAction a{std::move(label), std::move(command), std::nullopt, std::nullopt};
    if (!args.empty()) a.args = glz::raw_json(cloud::json::write(args));
    if (danger) a.danger = true;
    return a;
}

[[nodiscard]] proto::PageRow row(std::string icon, std::string title, std::string detail, std::vector<proto::PageAction> actions = {}) {
    proto::PageRow r;
    if (!icon.empty()) r.icon = std::move(icon);
    r.title = std::move(title);
    if (!detail.empty()) r.detail = std::move(detail);
    if (!actions.empty()) r.actions = std::move(actions);
    return r;
}

[[nodiscard]] std::string gigabytes(std::uint64_t bytes) { return std::format("{:.1f} GB", static_cast<double>(bytes) / 1e9); }

[[nodiscard]] proto::PageSection setup() {
    proto::PageSection s{"Connect Google Drive", "steps", {}};
    const auto step = [&](std::string title, std::string detail) {
        const std::string n = std::to_string(s.rows.size() + 1);
        s.rows.push_back(row("", std::move(title), std::move(detail), {action("Open", "open-step", {{"step", n}})}));
    };
    step("Create a Google Cloud project.", "Any name works. It's yours and only you use it.");
    step("Enable the Google Drive API", "for that project.");
    step("Set up the consent screen.", "Choose External and add your own Google account(s) under Test users.");
    step("Publish the app", "(Audience › Publish app). Otherwise Google signs mpvx out every 7 days. An \"unverified app\" notice when signing in is expected for a personal app.");
    step("Create an OAuth client", "of type Desktop app.");
    s.rows.push_back(row("", "Download the JSON and import it here.", "mpvx uses your own Google Cloud OAuth client, so your videos only travel between your computer and Google.",
                         {action("Import client_secret.json…", "import-client"), action("Enter by hand…", "enter-client")}));
    return s;
}

[[nodiscard]] proto::PageRow account_row(const Account& a, bool is_default) {
    const Args which{{"account", a.id}};
    std::string detail = a.display_name.empty() ? "" : a.email;
    const auto add = [&](std::string_view text) { detail += (detail.empty() ? "" : " · ") + std::string(text); };
    if (!a.status_message.empty() && a.state != AccountState::Connected) {
        add(a.status_message);
    } else if (a.quota_usage > 0) {
        add(a.quota_limit > 0 ? std::format("{} of {} used", gigabytes(a.quota_usage), gigabytes(a.quota_limit)) : std::format("{} used", gigabytes(a.quota_usage)));
    }
    if (!a.can_write) add("can't save to Drive");
    std::vector<proto::PageAction> actions;
    if (a.state == AccountState::NeedsSignIn) actions.push_back(action("Reconnect", "reconnect", which));
    if (a.state == AccountState::Connected && a.can_write && !is_default) actions.push_back(action("Save to this account by default", "use-account", which));
    if (a.state == AccountState::Connected && a.scopes != cloud::ScopeSet::Full) actions.push_back(action("Allow saving to any folder…", "allow-anywhere", which));
    actions.push_back(action("Remove…", "remove-account", which, true));
    proto::PageRow r = row("account", a.display_name.empty() ? a.email : a.display_name, std::move(detail), std::move(actions));
    r.state = std::string(cloud::state_label(a.state)) + (is_default ? " · default" : "");
    return r;
}

} // namespace

std::string setup_page(int step) {
    static constexpr std::array<std::string_view, 5> pages{"projectcreate", "apis/library/drive.googleapis.com", "auth/overview", "auth/audience", "auth/clients"};
    return step < 1 || step > static_cast<int>(pages.size()) ? std::string() : std::format("https://console.cloud.google.com/{}", pages[static_cast<std::size_t>(step - 1)]);
}

proto::PageUiParams make_page(const PageState& s) {
    proto::PageUiParams p;
    if (s.clients.empty()) {
        p.sections.push_back(setup());
        if (s.accounts.empty()) return p;
    }
    proto::PageSection accounts{"Accounts", std::nullopt, {}};
    for (const Account& a : s.accounts) {
        if (accounts.rows.size() < 100) accounts.rows.push_back(account_row(a, s.target && s.target->account == a.id));
    }
    if (!s.clients.empty()) {
        accounts.rows.push_back(s.accounts.empty() ? row("info", "No accounts yet", "Add your Google account to browse and save to Drive.", {action("Add account…", "sign-in")})
                                                   : row("", "Another Google account", "", {action("Add account…", "sign-in")}));
    }
    p.sections.push_back(std::move(accounts));

    if (!s.accounts.empty()) {
        p.sections.push_back({"Library", std::nullopt,
                              {row("folder", "Folders on Google Drive", "Their videos appear in your library. The folders are listed in Settings › Library.", {action("Add folder…", "add-folder")})}});
        proto::PageSection saving{"Saving", std::nullopt, {}};
        std::string where = "Not set";
        if (s.target) {
            const auto a = std::ranges::find(s.accounts, s.target->account, &Account::id);
            where = std::format("{}{}", s.target->folder_name.empty() ? "mpvx" : s.target->folder_name, a == s.accounts.end() ? "" : " · " + a->email);
        }
        saving.rows.push_back(row("folder", "Default folder for saved videos", where, {action("Change…", "set-target")}));
        saving.rows.push_back(row("link", "Save a video by its address", "Videos that are playing have “Save to Google Drive” in the player's menu.", {action("Save…", "save-link")}));
        if (s.other_window) saving.rows.push_back(row("info", "Transfers are managed by another mpvx window.", ""));
        if (s.tools.known) {
            if (s.tools.ytdlp.empty()) {
                saving.rows.push_back(row("warning", "yt-dlp not found", "Install it to save videos, or choose it below."));
            } else {
                saving.rows.push_back(row("check", std::format("yt-dlp {}", s.tools.ytdlp),
                                          s.tools.js_runtime.empty() ? "" : std::format("Uses {} for sites that need JavaScript.", s.tools.js_runtime)));
                if (s.tools.js_runtime.empty()) {
                    saving.rows.push_back(row("warning", "No JavaScript runtime found", "YouTube needs one. Install deno, or choose deno, node, bun or quickjs below."));
                }
            }
            if (!s.tools.ffmpeg) saving.rows.push_back(row("warning", "ffmpeg not found", "Without it, videos are saved in a lower quality."));
        }
        p.sections.push_back(std::move(saving));
    }

    if (!s.clients.empty()) {
        proto::PageSection clients{"OAuth clients", std::nullopt, {}};
        for (const cloud::OAuthClient& c : s.clients) {
            const auto used = std::ranges::count(s.accounts, c.id, &Account::client);
            const Args which{{"client", c.id}};
            std::vector<proto::PageAction> actions{action("Rename…", "rename-client", which)};
            if (used == 0) actions.push_back(action("Remove", "remove-client", which, true));
            clients.rows.push_back(row("settings", c.label, std::format("{} · {}", c.client_id, used == 1 ? "1 account" : std::format("{} accounts", used)), std::move(actions)));
            if (clients.rows.size() == 50) break;
        }
        clients.rows.push_back(row("", "Another client, or a new secret for one", "", {action("Import client_secret.json…", "import-client"), action("Enter by hand…", "enter-client")}));
        p.sections.push_back(std::move(clients));
    }
    return p;
}

} // namespace mpvx::gdrive
