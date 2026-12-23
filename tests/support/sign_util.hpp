#pragma once

// Ed25519 keys for tests, in place of the ones mpvx is built with.

#include <openssl/evp.h>

#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mpvx::test {

class SigningKey {
public:
    SigningKey() : key_(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"), EVP_PKEY_free) {
        if (!key_) throw std::runtime_error("no Ed25519");
    }
    [[nodiscard]] std::array<std::uint8_t, 32> public_key() const {
        std::array<std::uint8_t, 32> out{};
        std::size_t n = out.size();
        if (EVP_PKEY_get_raw_public_key(key_.get(), out.data(), &n) != 1) throw std::runtime_error("no public key");
        return out;
    }
    [[nodiscard]] std::string sign(std::string_view text) const {
        const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        std::string out(64, '\0');
        std::size_t n = out.size();
        if (EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key_.get()) != 1 ||
            EVP_DigestSign(ctx.get(), reinterpret_cast<unsigned char*>(out.data()), &n, reinterpret_cast<const unsigned char*>(text.data()), text.size()) != 1) {
            throw std::runtime_error("can't sign");
        }
        return out;
    }

private:
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key_;
};

} // namespace mpvx::test
