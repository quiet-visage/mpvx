#pragma once

// The passwords of plugins (docs/plugin-system-spec.md §10.1): each plugin has its own list. The
// keyring can wait for the user, so all of it runs on a thread of its own.

#include "mpvx/plugin.hpp"
#include "plugin/loop.hpp"
#include "plugin/secret_store.hpp"

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxSecrets = 64;  // of one plugin
inline constexpr std::size_t kMaxSecretBytes = 16u << 10;

[[nodiscard]] bool is_secret_key(std::string_view key) noexcept;  // [A-Za-z0-9._-]{1,128}

class Secrets {
public:
    using Open = std::function<OpenedSecretStore()>;
    struct Deps {
        std::filesystem::path file;                    // where there is no keyring
        Open open;                                     // the store; called once, when it is first needed
        std::function<void(std::function<void()>)> post;  // to T9
        std::function<void()> in_file;                 // on T9: the passwords are in the file
        std::function<void()> locked;                  // on T9: the user must unlock the keyring
    };
    explicit Secrets(Deps deps) : d_(std::move(deps)) {}
    ~Secrets() { stop(); }
    Secrets(const Secrets&) = delete;
    Secrets& operator=(const Secrets&) = delete;

    // On T9; so are the answers. NotFound only if there is no such entry, and Unavailable if that
    // can't be known, for example because the keyring stays locked.
    void get(const std::string& plugin, std::string key, std::function<void(Result<std::string>)> answer);
    void set(const std::string& plugin, const std::string& name, std::string key, std::string value, std::function<void(Result<void>)> answer);
    void erase(const std::string& plugin, std::string key, std::function<void(Result<void>)> answer);
    void keys(const std::string& plugin, std::function<void(Result<std::vector<std::string>>)> answer);
    void forget(const std::string& plugin, std::function<void(Result<void>)> answer);  // all of them

    // Copies what mpvx itself saved, under these kinds, in the keyring or in `file`. An entry that the
    // plugin has already stays as it is.
    struct Adopted {
        std::string kind;
        std::string prefix;  // the plugin's entry is called prefix + key
    };
    void adopt(const std::string& plugin, const std::string& name, std::vector<Adopted> kinds, std::filesystem::path file, std::function<void(Result<void>)> answer);

    void quit() { quitting_ = true; }  // what still waits ends soon. Any thread.
    void stop();

private:
    template <class T, class F>
    void run(std::function<void(Result<T>)> answer, F work);
    // On the worker
    void open();
    [[nodiscard]] sdk::Result<std::vector<std::string>> all_keys(const std::string& kind);

    const Deps d_;
    std::atomic<bool> quitting_{false};
    std::shared_ptr<SecretStore> store_;
    // Set while something couldn't be moved from the file to the keyring: both count then.
    std::unique_ptr<FileSecretStore> left_;
    Worker worker_;  // last, so that it ends first
};

} // namespace mpvx::plugin
