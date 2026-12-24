#pragma once

// The Google accounts: signing in, tokens, and what state they are in (docs/google-drive-spec.md
// §4). Any thread but the one that reads mpvx's messages, unless a function says otherwise.

#include "cloud/accounts.hpp"
#include "cloud/drive_api.hpp"
#include "gdrive/options.hpp"
#include "sdk/client.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::gdrive {

class AccountService {
public:
    struct Deps {
        sdk::Client& mpvx;
        const Options& options;
        std::filesystem::path state_dir;
        const std::atomic<bool>& quitting;
        std::function<void()> changed;    // something that is shown
        std::function<void()> connected;  // an account can be used now
    };
    explicit AccountService(Deps deps);

    // Any thread, without waiting.
    [[nodiscard]] std::vector<cloud::Account> accounts() const;
    [[nodiscard]] std::vector<cloud::OAuthClient> clients() const;
    [[nodiscard]] std::optional<cloud::Account> account(std::string_view id) const;
    [[nodiscard]] std::optional<cloud::SaveTarget> target() const;
    [[nodiscard]] std::shared_ptr<cloud::DriveApi> api(std::string_view account) const;  // null: not signed in

    // Takes over what the plugin of another mpvx window has changed. Accounts that are new here are
    // Refreshing until they are checked.
    void look() { change({}); }
    // Asks Google whether the account still works, and how full it is.
    void check(const std::string& account);
    // What mpvx or the user wants can be what started the plugin, before the accounts were checked:
    // the connection, made now if it isn't there yet, and the accounts once each has been checked.
    [[nodiscard]] std::shared_ptr<cloud::DriveApi> first_api(const std::string& account);
    [[nodiscard]] std::vector<cloud::Account> checked_accounts();
    // What an answer from Google says about the account.
    void note(const std::string& account, const cloud::Error& e);
    // Something else that keeps a connected account from working. It is checked again later.
    void trouble(const std::string& account, std::string message);

    // Both during a command only: mpvx opens the browser.
    [[nodiscard]] cloud::Result<cloud::Account> sign_in(const std::string& client, const std::optional<std::string>& reconnect, cloud::ScopeSet scopes);
    void remove(const std::string& account);

    [[nodiscard]] cloud::Result<void> store_client(const cloud::ImportedClient& c);
    void rename_client(std::string_view id, std::string label);
    [[nodiscard]] cloud::Result<void> remove_client(const std::string& id);

    void set_target(cloud::SaveTarget t);
    // The folder for saved videos, which is made the first time.
    [[nodiscard]] cloud::Result<std::string> mpvx_folder(const std::string& account);
    void made_folder(const std::string& account, const std::string& folder);  // so mpvx may save into it
    void library_offered(const std::string& account);
    void used(const std::string& account);

private:
    [[nodiscard]] cloud::Result<std::string> secret(const std::string& key) const;
    [[nodiscard]] cloud::Result<void> keep_secret(const std::string& key, const std::string& value) const;
    void forget_secret(const std::string& key) const;
    [[nodiscard]] std::shared_ptr<cloud::TokenProvider> tokens(const std::string& account, const std::string& client_id, std::string refresh_token);
    void connect(const std::string& account, std::shared_ptr<cloud::TokenProvider> tokens);
    [[nodiscard]] std::shared_ptr<cloud::DriveApi> connection(const std::string& account);
    [[nodiscard]] std::unique_lock<std::mutex> only_check(const std::string& account);
    void check_now(const std::string& account);
    void set_state(const std::string& account, cloud::AccountState s, std::string message = {});
    void change(const std::function<void(cloud::Registry&)>& edit);  // of what is saved

    const Deps d_;
    mutable std::mutex mu_;
    cloud::Registry registry_;
    std::map<std::string, std::shared_ptr<cloud::DriveApi>, std::less<>> apis_;
    cloud::RegistryFile file_;
    std::mutex folder_;      // held while the mpvx folder is made
    std::mutex connecting_;  // held while a password is read
    std::map<std::string, std::mutex> checks_;  // of an account: held during its check. The map is under mu_.
};

} // namespace mpvx::gdrive
