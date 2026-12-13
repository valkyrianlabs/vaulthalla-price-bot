// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

// Ed25519 over the exact artifact bytes, as the reference signs (price_bot/publish/signing.py). The hosted daemon signs
// with a PEM key through OpenSSL (pricebot-host); the server will inject a key-slot signer. Ed25519 is deterministic,
// so the same key and bytes always give the same signature.
namespace vh::pricebot {

class Signer {
public:
    virtual ~Signer() = default;
    // The 64-byte Ed25519 signature of `message`.
    [[nodiscard]] virtual std::string sign(std::string_view message) const = 0;
    // The matching public key as a PEM SubjectPublicKeyInfo ("-----BEGIN PUBLIC KEY-----"), the format the reference
    // writes to its public key file and the server reads.
    [[nodiscard]] virtual std::string public_key_pem() const = 0;
};

class Verifier {
public:
    virtual ~Verifier() = default;
    // Used only after verifying the manifest with the pinned publisher. No fallback for unsupported hosts.
    [[nodiscard]] virtual std::unique_ptr<Verifier> profile_verifier(std::string_view) const { return {}; }
    // Whether `signature` (64 raw bytes) is a valid Ed25519 signature of `message`.
    [[nodiscard]] virtual bool verify(std::string_view message, std::string_view signature) const = 0;
};

// A detached signature file: base64 of the signature and one "\n" (write_signature).
[[nodiscard]] std::string signature_file_bytes(std::string_view signature);

// The signature in a detached signature file: surrounding ASCII whitespace stripped (the reference's .strip()), then
// strict base64 of exactly 64 bytes. nullopt otherwise.
[[nodiscard]] std::optional<std::string> read_signature_file(std::string_view contents);

}  // namespace vh::pricebot
