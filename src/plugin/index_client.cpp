#include "plugin/index_client.hpp"

#include "fs_util.hpp"
#include "sdk/http.hpp"
#include "sdk/json.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <utility>

namespace mpvx::plugin {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace index_json {
struct Repository {
    std::int64_t id{0};
};
} // namespace index_json

namespace {

constexpr std::string_view kIndexUrl = "https://github.com/quiet-visage/mpvx-plugins/releases/latest/download/index.json";
constexpr std::string_view kApi = "https://api.github.com/repos/";
constexpr std::size_t kMaxIndex = 4u << 20;
constexpr std::size_t kMaxApiReply = 4u << 20;
constexpr auto kIndexTimeout = 15s;
constexpr auto kPackageTimeout = 10min;
constexpr auto kApiPause = 60s;  // when GitHub refuses without saying for how long
constexpr std::int64_t kReserve = 10;  // requests that are kept for installing, which takes two
constexpr auto kRepositoryAge = 24h;
constexpr std::size_t kMaxAvatar = 1u << 20;

[[nodiscard]] std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

[[nodiscard]] std::optional<std::int64_t> number(std::string_view s) {
    std::int64_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || end != s.data() + s.size() || v < 0) return std::nullopt;
    return v;
}

[[nodiscard]] std::unexpected<InstallFailure> rate_limited(std::chrono::system_clock::duration wait) {
    const auto minutes = std::chrono::ceil<std::chrono::minutes>(wait).count();
    return std::unexpected(InstallFailure{InstallError::RateLimited, std::format("GitHub allows only a limited number of requests per hour. Try again in {}.",
                                                                                 minutes <= 1 ? "a minute" : std::format("{} minutes", minutes))});
}

// The end of its file's name, by which it is decoded; "" = it isn't one that mpvx shows.
[[nodiscard]] std::string_view picture_type(std::string_view bytes) {
    if (bytes.starts_with("\x89PNG\r\n\x1a\n")) return ".png";
    if (bytes.starts_with("\xff\xd8\xff")) return ".jpg";
    return "";
}

class Sha256 {
public:
    Sha256() : ctx_(EVP_MD_CTX_new(), EVP_MD_CTX_free) { ok_ = ctx_ && EVP_DigestInit_ex(ctx_.get(), EVP_sha256(), nullptr) == 1; }
    void add(std::string_view s) { ok_ = ok_ && EVP_DigestUpdate(ctx_.get(), s.data(), s.size()) == 1; }
    [[nodiscard]] std::string hex() {
        std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
        unsigned int n = 0;
        std::string out;
        if (!ok_ || EVP_DigestFinal_ex(ctx_.get(), bytes.data(), &n) != 1) return out;
        for (unsigned int i = 0; i < n; ++i) out += std::format("{:02x}", bytes[i]);
        return out;
    }

private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx_;
    bool ok_{false};
};

} // namespace

std::unexpected<InstallFailure> install_failure(InstallError e) { return std::unexpected(InstallFailure{e, std::string(install_error_text(e))}); }

Fetch https_fetch(const std::atomic<bool>* cancel) {
    return [cancel](const std::string& url, std::chrono::milliseconds timeout, const std::function<bool(std::string_view)>& sink) {
        sdk::HttpRequest req;
        req.url = url;
        req.headers = {"Accept: application/vnd.github+json, application/octet-stream, */*"};
        req.on_data = sink;
        req.cancel = cancel;
        req.timeout_ms = static_cast<long>(timeout.count());
        FetchReply reply;
        if (auto r = sdk::http_perform(req)) {
            reply.status = r->status;
            reply.header = [r = std::move(*r)](std::string_view name) { return std::string(r.header(name)); };
        }
        return reply;
    };
}

namespace {

consteval PublicKey public_key(std::string_view hex) {
    PublicKey key{};
    if (hex.size() != key.size() * 2) throw "a public key has 64 hex digits";
    for (std::size_t i = 0; i < hex.size(); ++i) {
        const std::size_t digit = std::string_view("0123456789abcdef").find(hex[i]);
        if (digit == std::string_view::npos) throw "not a hex digit";
        key[i / 2] = static_cast<std::uint8_t>(key[i / 2] * 16 + digit);
    }
    return key;
}

}  // namespace

const std::vector<PublicKey>& index_keys() {
    // The public halves. mpvx's owner made them and keeps the private ones offline: scripts/plugin-index/README.md
    static const std::vector<PublicKey> keys{
        public_key("850abdd8ed8255144d90126c761ca1fafc11b44ca9aebc2af43d7ae410dab2ec"),  // current
        public_key("80cf504299b8e7c68f28a0f00e06c4fe9d6e93b6c5f58d1b263112162fcd04da"),  // next
    };
    return keys;
}

IndexClient::IndexClient(Fetch fetch, std::vector<PublicKey> keys, fs::path copy)
    : fetch_(std::move(fetch)), keys_(std::move(keys)), copy_(std::move(copy)) {}

Installed<std::string> IndexClient::get(const std::string& url, std::size_t limit) const {
    std::string body;
    bool too_long = false;
    const FetchReply r = fetch_(url, kIndexTimeout, [&](std::string_view part) {
        too_long = body.size() + part.size() > limit;
        if (!too_long) body += part;
        return !too_long;
    });
    if (too_long) return install_failure(InstallError::BadIndex);
    if (r.status < 200 || r.status > 299) return install_failure(InstallError::Offline);
    return body;
}

std::optional<Index> IndexClient::saved() const {
    const std::string text = read_file(copy_);
    if (!verify_index(text, read_file(copy_.string() + ".sig"), keys_)) return std::nullopt;
    auto index = read_index(text, 0);
    if (!index) return std::nullopt;
    return std::move(*index);
}

Installed<Index> IndexClient::refresh(std::uint64_t last_serial) {
    const std::string url(kIndexUrl);
    // The two files are separate downloads: a release in between gives a pair that doesn't match.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto text = get(url, kMaxIndex);
        if (!text) return std::unexpected(text.error());
        const auto signature = get(url + ".sig", 64);
        if (!signature && signature.error().error == InstallError::Offline) return std::unexpected(signature.error());
        if (!signature || !verify_index(*text, *signature, keys_)) continue;
        auto index = read_index(*text, last_serial);
        if (!index) return install_failure(index.error());
        // The signature second: with only one of them, the copy counts as damaged and is replaced later.
        (void)(write_private_file_atomic(copy_, *text) && write_private_file_atomic(copy_.string() + ".sig", *signature));
        return std::move(*index);
    }
    return install_failure(InstallError::BadSignature);
}

// GitHub allows few requests without an account. After a refusal, none is sent before the time it names.
Installed<std::string> IndexClient::api(const std::string& path) {
    const auto now = std::chrono::system_clock::now();
    if (now >= api_blocked_until_) {
        std::string body;
        const FetchReply r = fetch_(std::string(kApi) + path, kIndexTimeout, [&](std::string_view part) {
            body += part;
            return body.size() <= kMaxApiReply;
        });
        const auto reset = number(r.header("x-ratelimit-reset"));
        if (const auto left = number(r.header("x-ratelimit-remaining")); left && reset) {
            api_left_ = *left;
            api_reset_ = std::min<std::chrono::system_clock::time_point>(std::chrono::sys_seconds(std::chrono::seconds(std::min<std::int64_t>(*reset, 1LL << 33))), now + 24h);
        }
        if (r.status >= 200 && r.status <= 299) return body;
        if (r.status == 404) return install_failure(InstallError::NoRelease);
        if (r.status != 403 && r.status != 429) return install_failure(InstallError::Offline);
        api_blocked_until_ = now + kApiPause;
        if (const auto wait = number(r.header("retry-after"))) {
            api_blocked_until_ = now + std::chrono::seconds(std::min<std::int64_t>(*wait, 86'400));
        } else if (reset) {
            const std::chrono::sys_seconds at{std::chrono::seconds(std::min<std::int64_t>(*reset, 1LL << 33))};
            api_blocked_until_ = std::clamp<std::chrono::system_clock::time_point>(at, now + 1s, now + 24h);
        }
    }
    return rate_limited(api_blocked_until_ - now);
}

// The copy is GitHub's own answer, and the picture beside it.
Installed<RepositoryInfo> IndexClient::repository(const std::string& repo, const fs::path& folder) {
    const auto unreadable = [] { return std::unexpected(InstallFailure{InstallError::BadIndex, "GitHub's answer can't be read."}); };
    if (!is_repository(repo)) return unreadable();
    std::string base = repo;
    std::ranges::transform(base, base.begin(), [](char c) { return c == '/' ? '+' : c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    const fs::path file = folder / (base + ".json");
    const auto picture = [&](std::string_view type) { return folder / std::format("{}{}", base, type); };
    const auto with_picture = [&](RepositoryInfo info) {
        std::error_code ec;
        for (const std::string_view type : {".png", ".jpg"}) {
            if (fs::exists(picture(type), ec)) info.avatar = picture(type);
        }
        return info;
    };

    const auto copy = read_repository(read_file(file));
    std::error_code ec;
    const auto written = fs::last_write_time(file, ec);
    const auto age = fs::file_time_type::clock::now() - written;
    if (copy && !ec && age >= 0s && age < kRepositoryAge) return with_picture(copy->info);

    const auto now = std::chrono::system_clock::now();
    const auto text = api_left_ < kReserve && now < api_reset_ ? Installed<std::string>(rate_limited(api_reset_ - now)) : api(repo);
    if (!text) {
        if (copy) return with_picture(copy->info);
        if (text.error().error == InstallError::NoRelease) return std::unexpected(InstallFailure{InstallError::NoRelease, "There is no such repository on GitHub."});
        return std::unexpected(text.error());
    }
    const auto fresh = read_repository(*text);
    if (!fresh) return unreadable();
    if (!fresh->avatar_url.empty()) {
        const std::string url = fresh->avatar_url + (fresh->avatar_url.contains('?') ? "&s=96" : "?s=96");
        const auto bytes = get(url, kMaxAvatar);
        const std::string_view type = bytes ? picture_type(*bytes) : "";
        if (!type.empty() && write_file_atomic(picture(type), *bytes, false)) fs::remove(picture(type == ".png" ? ".jpg" : ".png"), ec);
    }
    (void)write_file_atomic(file, *text, false);
    return with_picture(fresh->info);
}

Installed<IndexClient::Unlisted> IndexClient::latest_release(const std::string& repo, std::string_view platform) {
    if (!is_repository(repo)) return install_failure(InstallError::NoRelease);
    const auto about = api(repo);
    if (!about) return std::unexpected(about.error());
    index_json::Repository repository;
    if (sdk::json::read_into(repository, *about) || repository.id <= 0) return install_failure(InstallError::NoRelease);
    const auto text = api(repo + "/releases/latest");
    if (!text) return std::unexpected(text.error());
    const auto release = read_release(*text);
    if (!release) return install_failure(InstallError::NoRelease);
    auto asset = pick_unlisted_asset(release->assets, platform);
    if (!asset) return install_failure(asset.error());
    return Unlisted{repository.id, release->version, std::move(*asset)};
}

Installed<void> IndexClient::package(const Asset& asset, const fs::path& file) const {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    Sha256 hash;
    std::uint64_t size = 0;
    const FetchReply r = fetch_(asset.url, kPackageTimeout, [&](std::string_view part) {
        size += part.size();
        if (size > asset.size) return false;
        hash.add(part);
        return static_cast<bool>(out.write(part.data(), static_cast<std::streamsize>(part.size())));
    });
    out.close();
    if (size > asset.size) return install_failure(InstallError::WrongSize);
    if (!out) return install_failure(InstallError::DiskFull);
    if (r.status < 200 || r.status > 299) return install_failure(InstallError::Offline);
    if (size != asset.size) return install_failure(InstallError::WrongSize);
    if (hash.hex() != asset.sha256) return install_failure(InstallError::WrongHash);
    return {};
}

} // namespace mpvx::plugin
