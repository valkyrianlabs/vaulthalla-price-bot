// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// SHA-256 and base64, the two encodings the artifacts use (content and snapshot hashes; detached signatures). Both are
// implemented here rather than taken from a library so that pricebot-core, which the server links, gains no
// dependency for them; the tests check SHA-256 against the FIPS 180-4 vectors and against OpenSSL.
namespace vh::pricebot {

[[nodiscard]] std::array<std::uint8_t, 32> sha256(std::string_view data);

// Lowercase hex, as hashlib's hexdigest() writes it.
[[nodiscard]] std::string sha256_hex(std::string_view data);

// Standard alphabet with padding (base64.b64encode).
[[nodiscard]] std::string base64_encode(std::string_view data);

// Strict: the standard alphabet, correct padding, nothing else (no whitespace). nullopt otherwise.
[[nodiscard]] std::optional<std::string> base64_decode(std::string_view text);

}  // namespace vh::pricebot
