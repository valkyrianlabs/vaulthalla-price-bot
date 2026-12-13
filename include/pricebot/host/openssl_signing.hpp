// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/signing.hpp"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

// Ed25519 through OpenSSL's libcrypto (EVP), with the key files the reference uses (price_bot/publish/signing.py):
// the private key as unencrypted PKCS#8 PEM ("-----BEGIN PRIVATE KEY-----"), the public key as SubjectPublicKeyInfo
// PEM ("-----BEGIN PUBLIC KEY-----"). Any key that is not Ed25519 is refused. Host only (pricebot-host): the server
// signs with its own key slot.
namespace vh::pricebot::host {

class KeyError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class OpenSslSigner final : public Signer {
public:
    // Throws KeyError.
    // A fresh per-publication profile signer. Its private key never leaves the OpenSSL handle.
    static OpenSslSigner generate();
    static OpenSslSigner from_pem(std::string_view private_key_pem);
    static OpenSslSigner from_file(const std::filesystem::path& path);
    // Reads the PEM from inherited file descriptor `fd` to its end (at most kMaxKeyBytes), closes it whatever happens,
    // and wipes the bytes read once the key is parsed (PRICE_BOT_SIGNING_PRIVATE_KEY_FD).
    static OpenSslSigner from_fd(int fd);
    static constexpr std::size_t kMaxKeyBytes = 64u * 1024;

    OpenSslSigner(OpenSslSigner&&) noexcept;
    OpenSslSigner& operator=(OpenSslSigner&&) noexcept;
    ~OpenSslSigner() override;

    [[nodiscard]] std::string sign(std::string_view message) const override;
    [[nodiscard]] std::string public_key_pem() const override;

private:
    struct Key;
    explicit OpenSslSigner(std::unique_ptr<Key> key);
    std::unique_ptr<Key> key_;
};

class OpenSslVerifier final : public Verifier {
public:
    // Throws KeyError.
    static OpenSslVerifier from_pem(std::string_view public_key_pem);
    static OpenSslVerifier from_file(const std::filesystem::path& path);

    OpenSslVerifier(OpenSslVerifier&&) noexcept;
    OpenSslVerifier& operator=(OpenSslVerifier&&) noexcept;
    ~OpenSslVerifier() override;

    [[nodiscard]] std::unique_ptr<Verifier> profile_verifier(std::string_view pem) const override;
    [[nodiscard]] bool verify(std::string_view message, std::string_view signature) const override;

private:
    struct Key;
    explicit OpenSslVerifier(std::unique_ptr<Key> key);
    std::unique_ptr<Key> key_;
};

struct KeyPairPem {
    std::string private_key;  // PKCS#8 PEM, unencrypted
    std::string public_key;   // SubjectPublicKeyInfo PEM
};

// A new Ed25519 key pair from OpenSSL's CSPRNG. Throws KeyError.
[[nodiscard]] KeyPairPem generate_key_pair();

// `keygen`: writes a new key pair, the private key 0600 and the public key 0644, creating missing parent directories
// (0700). Refuses (KeyError) when either file exists; never overwrites.
void write_new_key_pair(const std::filesystem::path& private_key_path, const std::filesystem::path& public_key_path);

// SHA-256 through libcrypto, lowercase hex: a cross-check for pricebot-core's own implementation.
[[nodiscard]] std::string openssl_sha256_hex(std::string_view data);

}  // namespace vh::pricebot::host
