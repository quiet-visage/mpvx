#pragma once

// GitHub and the plugin index for tests, in memory: signed lists, releases, and packages made with
// Python's tarfile.

#include "plugin/index_client.hpp"
#include "support/sign_util.hpp"
#include "support/test_util.hpp"

#include <openssl/evp.h>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::test {

inline std::string sha256_hex(std::string_view s) {
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    EVP_Digest(s.data(), s.size(), out, &n, EVP_sha256(), nullptr);
    std::string hex;
    for (unsigned int i = 0; i < n; ++i) hex += std::format("{:02x}", out[i]);
    return hex;
}

// A .tar.gz of a folder's content.
inline std::string pack(const std::filesystem::path& folder) {
    const std::filesystem::path file = folder.string() + ".packed.tar.gz";
    if (std::system(std::format("tar -czf '{}' -C '{}' .", file.string(), folder.string()).c_str()) != 0) throw std::runtime_error("tar");
    std::string bytes = read_text(file);
    std::filesystem::remove(file);
    return bytes;
}

class FakeGithub {
public:
    struct Reply {
        long status{200};
        std::string body;
        std::map<std::string, std::string, std::less<>> headers;
    };
    static constexpr std::string_view kIndex = "https://github.com/quiet-visage/mpvx-plugins/releases/latest/download/index.json";

    SigningKey key;

    void set(std::string url, Reply r) {
        std::lock_guard lock(mutex_);
        replies_[std::move(url)] = std::move(r);
    }
    void set_index(const std::string& text) {
        set(std::string(kIndex), {200, text, {}});
        set(std::string(kIndex) + ".sig", {200, key.sign(text), {}});
    }
    [[nodiscard]] int requests(std::string_view part) const {
        std::lock_guard lock(mutex_);
        int n = 0;
        for (const std::string& u : seen_) n += u.contains(part) ? 1 : 0;
        return n;
    }
    [[nodiscard]] plugin::Fetch fetch() {
        return [this](const std::string& url, std::chrono::milliseconds, const std::function<bool(std::string_view)>& sink) {
            std::lock_guard lock(mutex_);
            seen_.push_back(url);
            plugin::FetchReply out;
            const auto it = replies_.find(url);
            if (it == replies_.end()) return out;  // can't be reached
            const Reply reply = it->second;
            out.status = reply.status;
            out.header = [h = reply.headers](std::string_view name) {
                const auto f = h.find(name);
                return f == h.end() ? std::string() : f->second;
            };
            if (reply.status / 100 != 2) return out;
            // In two parts, as from a network.
            const std::string_view body = reply.body;
            if (sink(body.substr(0, body.size() / 2))) (void)sink(body.substr(body.size() / 2));
            return out;
        };
    }

private:
    mutable std::mutex mutex_;
    std::map<std::string, Reply> replies_;
    std::vector<std::string> seen_;
};

} // namespace mpvx::test
