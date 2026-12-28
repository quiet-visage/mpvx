#include "plugin/secrets.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace mpvx::plugin {

namespace {

[[nodiscard]] std::string kind_of(const std::string& plugin) { return "plugin:" + plugin; }

[[nodiscard]] Error translated(const sdk::Error& e) {
    if (e.code == sdk::ErrorCode::NotFound) return fail(ErrorCode::NotFound, "there is no such entry").error();
    const bool locked = e.code == sdk::ErrorCode::Timeout || e.code == sdk::ErrorCode::Cancelled;
    // Without e.message, which can contain the path of the user's profile.
    return fail(ErrorCode::Unavailable, locked ? "the keyring stayed locked" : "the passwords can't be read or saved",
                locked ? "Unlock your keyring to continue." : "mpvx can't use the place where passwords are saved.")
        .error();
}

} // namespace

bool is_secret_key(std::string_view key) noexcept {
    return !key.empty() && key.size() <= 128 && std::ranges::all_of(key, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    });
}

void Secrets::open() {
    if (store_) return;
    const OpenedSecretStore opened = d_.open();
    store_ = opened.store;
    if (!opened.keyring) return d_.post(d_.in_file);
    opened.keyring->cancelled = [this] { return quitting_.load(); };
    opened.keyring->on_unlock_prompt = [this](bool waiting) {
        if (waiting) d_.post(d_.locked);
    };
    move_secrets(d_.file, *store_, [](const SecretStore::Item& it) { return std::format("mpvx: {}", it.kind); });
    std::error_code ec;
    if (std::filesystem::exists(d_.file, ec)) left_ = std::make_unique<FileSecretStore>(d_.file);
}

template <class T, class F>
void Secrets::run(std::function<void(Result<T>)> answer, F work) {
    worker_.post([this, answer = std::move(answer), work = std::move(work)] {
        Result<T> result;
        if (quitting_) {
            result = fail(ErrorCode::Unavailable, "mpvx is closing");
        } else {
            open();
            result = work();
        }
        d_.post([answer, result = std::move(result)]() mutable { answer(std::move(result)); });
    });
}

sdk::Result<std::vector<std::string>> Secrets::all_keys(const std::string& kind) {
    auto keys = store_->keys(kind);
    if (keys && left_) {
        if (auto more = left_->keys(kind)) {
            keys->append_range(*more);
            std::ranges::sort(*keys);
            const auto twice = std::ranges::unique(*keys);
            keys->erase(twice.begin(), twice.end());
        } else {
            keys = std::move(more);
        }
    }
    return keys;
}

void Secrets::get(const std::string& plugin, std::string key, std::function<void(Result<std::string>)> answer) {
    run(std::move(answer), [this, kind = kind_of(plugin), key = std::move(key)]() -> Result<std::string> {
        auto value = store_->get(kind, key);
        if (!value && value.error().code == sdk::ErrorCode::NotFound && left_) value = left_->get(kind, key);
        if (!value) return std::unexpected(translated(value.error()));
        return std::move(*value);
    });
}

void Secrets::set(const std::string& plugin, const std::string& name, std::string key, std::string value, std::function<void(Result<void>)> answer) {
    run(std::move(answer), [this, kind = kind_of(plugin), name, key = std::move(key), value = std::move(value)]() -> Result<void> {
        const auto keys = all_keys(kind);
        if (!keys) return std::unexpected(translated(keys.error()));
        if (keys->size() >= kMaxSecrets && !std::ranges::contains(*keys, key)) {
            return fail(ErrorCode::NotNow, std::format("A plugin can save at most {} entries.", kMaxSecrets));
        }
        if (const auto saved = store_->put(kind, key, value, std::format("mpvx: {} ({})", name, key)); !saved) return std::unexpected(translated(saved.error()));
        if (left_) (void)left_->erase(kind, key);  // the old value
        return {};
    });
}

void Secrets::erase(const std::string& plugin, std::string key, std::function<void(Result<void>)> answer) {
    run(std::move(answer), [this, kind = kind_of(plugin), key = std::move(key)]() -> Result<void> {
        auto erased = store_->erase(kind, key);
        if (erased && left_) erased = left_->erase(kind, key);
        if (!erased && erased.error().code != sdk::ErrorCode::NotFound) return std::unexpected(translated(erased.error()));
        return {};
    });
}

void Secrets::keys(const std::string& plugin, std::function<void(Result<std::vector<std::string>>)> answer) {
    run(std::move(answer), [this, kind = kind_of(plugin)]() -> Result<std::vector<std::string>> {
        auto keys = all_keys(kind);
        if (!keys) return std::unexpected(translated(keys.error()));
        return std::move(*keys);
    });
}

void Secrets::forget(const std::string& plugin, std::function<void(Result<void>)> answer) {
    run(std::move(answer), [this, kind = kind_of(plugin)]() -> Result<void> {
        const auto keys = all_keys(kind);
        if (!keys) return std::unexpected(translated(keys.error()));
        for (const std::string& key : *keys) {
            auto erased = store_->erase(kind, key);
            if (erased && left_) erased = left_->erase(kind, key);
            if (!erased) return std::unexpected(translated(erased.error()));  // the next would ask again to unlock the keyring
        }
        return {};
    });
}

void Secrets::adopt(const std::string& plugin, const std::string& name, std::vector<Adopted> kinds, std::filesystem::path file, std::function<void(Result<void>)> answer) {
    run(std::move(answer), [this, kind = kind_of(plugin), name, kinds = std::move(kinds), file = std::move(file)]() -> Result<void> {
        const auto mine = all_keys(kind);
        if (!mine) return std::unexpected(translated(mine.error()));
        FileSecretStore old(file);
        for (const Adopted& a : kinds) {
            for (SecretStore* const from : {store_.get(), static_cast<SecretStore*>(&old)}) {
                const auto keys = from->keys(a.kind);
                if (!keys) return std::unexpected(translated(keys.error()));
                for (const std::string& key : *keys) {
                    const std::string own = a.prefix + key;
                    if (!is_secret_key(own) || std::ranges::contains(*mine, own)) continue;
                    const auto value = from->get(a.kind, key);
                    if (!value && value.error().code == sdk::ErrorCode::NotFound) continue;
                    if (!value) return std::unexpected(translated(value.error()));  // the next would ask again to unlock the keyring
                    if (const auto saved = store_->put(kind, own, *value, std::format("mpvx: {} ({})", name, own)); !saved) return std::unexpected(translated(saved.error()));
                }
            }
        }
        return {};
    });
}

void Secrets::stop() {
    quit();
    worker_.stop();
}

} // namespace mpvx::plugin
