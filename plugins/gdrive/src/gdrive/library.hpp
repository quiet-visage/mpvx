#pragma once

// What mpvx's library shows of Drive: the folders one can add, and the lists of what is in them
// (docs/plugin-system-spec.md §9). mpvx keeps the lists; this sends what has changed.

#include "cloud/listing.hpp"
#include "gdrive/account_service.hpp"
#include "gdrive/uri.hpp"
#include "sdk/client.hpp"
#include "sdk/wire/source.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::gdrive {

struct SharedDrive {
    std::string id, name;
};
struct KnownFolder {
    std::string name;
    std::string drive;  // the shared drive it is in, "" = none
};

class Library {
public:
    struct Deps {
        sdk::Client& mpvx;
        AccountService& accounts;
        std::filesystem::path cache_dir;
        std::function<void(const std::string& file, const std::string& link)> saw_thumbnail;
    };
    // `folders`: the user's library folders from this plugin.
    Library(Deps deps, std::vector<std::string> folders);

    // Tells mpvx about every folder and its state. Any thread, without waiting.
    void describe();
    // During a command: adds a folder to the user's library.
    [[nodiscard]] cloud::Result<void> add(const Address& a);
    void set_folders(const std::vector<std::string>& folders);  // all that the user has
    // During a command: takes the folders of an account out of it.
    void forget(const std::string& account);
    // Offers the folder for saved videos, once for each account.
    void offer_mpvx_folder(const std::string& account);

    // mpvx has asked for sync(), which comes soon.
    void asked_for(const std::string& account);
    // These work on one thread, one after the other.
    void sync(const std::string& account, const std::optional<std::string>& cursor);
    void uploaded(const std::string& account, const std::string& file);

    // The shared drives of an account, from Google.
    [[nodiscard]] cloud::Result<std::vector<SharedDrive>> shared_drives(const std::string& account);
    [[nodiscard]] std::vector<SharedDrive> known_drives(const std::string& account);  // without asking
    void saw_folder(const std::string& account, const std::string& id, KnownFolder f);

private:
    struct Space {
        std::string root_id;                                     // of My Drive
        std::set<std::string, std::less<>> folders;              // all that were listed
        std::map<std::string, std::string, std::less<>> drives;  // ID → name
        std::map<std::string, KnownFolder, std::less<>> known;   // folders one may have in the library
        std::map<std::string, std::string> renamed;              // of those: what this sync has found
        std::set<cloud::Corpus> gone;                            // that Google didn't let us list
    };
    class Pages;
    [[nodiscard]] Space& space_locked(const std::string& account);
    [[nodiscard]] std::string name_locked(const Address& a, const cloud::Account* account);
    [[nodiscard]] bool gone_locked(const Address& a);
    void save(const std::string& account);
    void learn(const std::string& account, cloud::DriveApi& api);
    [[nodiscard]] plugin::wire::RootsParams roots(const std::vector<std::string>& add, const std::vector<std::string>& forget);
    [[nodiscard]] plugin::Result<plugin::wire::RootsResult> change(const std::vector<std::string>& add, const std::vector<std::string>& forget);
    [[nodiscard]] std::set<cloud::Corpus> wanted(const std::string& account);
    [[nodiscard]] static std::vector<std::string> parents_of(const cloud::IndexNode& n, const Space& s);
    static void saw_name(const cloud::wire::File& folder, Space& s);
    bool add_file(const cloud::wire::File& f, const Space& s, Pages& out) const;
    void add_upload(cloud::DriveApi& api, const std::string& id, Space& s, Pages& out) const;
    [[nodiscard]] cloud::Result<std::string> list_all(cloud::DriveApi& api, const cloud::Corpus& c, Space& s, Pages& out);
    [[nodiscard]] cloud::Result<std::string> list_changes(cloud::DriveApi& api, const cloud::Corpus& c, std::string token, Space& s, Pages& out);

    const Deps d_;
    std::mutex sending_;  // the descriptions arrive in the order in which they were made
    std::mutex mu_;       // of the rest
    std::set<std::string> folders_;  // the user's library folders
    std::map<std::string, Space> spaces_;
    std::set<std::string> asked_;  // accounts for which mpvx waits for a sync
    std::map<std::string, std::set<std::string>> uploaded_;  // files that the next sync takes along
};

} // namespace mpvx::gdrive
