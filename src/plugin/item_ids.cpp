#include "plugin/item_ids.hpp"

#include "mpvx/watch_history.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <array>
#include <cstddef>
#include <stdexcept>
#include <utility>

namespace mpvx::plugin {

namespace {

constexpr std::size_t kIdBytes = 16;
// An ID that was forgotten is `not_found`, and the plugin asks for the list again.
constexpr std::size_t kMaxItems = 200'000;

[[nodiscard]] std::string hex(const unsigned char* bytes, std::size_t n) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < n; ++i) {
        out += digits[bytes[i] >> 4];
        out += digits[bytes[i] & 15];
    }
    return out;
}

} // namespace

std::string ItemIds::id_for(const Item& item) {
    const std::string key = history_key_for(item.path);
    std::array<unsigned char, EVP_MAX_MD_SIZE> mac{};
    unsigned int size = 0;
    if (!HMAC(EVP_sha256(), salt_.data(), static_cast<int>(salt_.size()), reinterpret_cast<const unsigned char*>(key.data()), key.size(),
              mac.data(), &size)) {
        throw std::runtime_error("HMAC-SHA-256 isn't available");
    }
    std::string id = hex(mac.data(), kIdBytes);
    std::lock_guard lock(mutex_);
    if (items_.size() >= kMaxItems && !items_.contains(id)) items_.clear();
    items_.insert_or_assign(id, item);
    return id;
}

std::optional<ItemIds::Item> ItemIds::find(std::string_view id) const {
    std::lock_guard lock(mutex_);
    const auto it = items_.find(std::string(id));
    return it == items_.end() ? std::nullopt : std::optional(it->second);
}

std::string random_hex_128() {
    std::array<unsigned char, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) throw std::runtime_error("no random numbers");
    return hex(bytes.data(), bytes.size());
}

} // namespace mpvx::plugin
