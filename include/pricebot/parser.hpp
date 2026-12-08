// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/models.hpp"

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The parser boundary: a provider's fetched pricing source in, its rating profiles out. Refresh (P2) calls it in
// process; the server (P5) will put a sandboxed helper behind the same interface. Nothing here fetches, stores or
// reads a clock: every input that varies between runs is passed in, so the same bytes and inputs give the same
// profiles.
namespace vh::pricebot {

// What the reference's build_profiles(payload, catalog_version, source_snapshot_sha256) takes besides the payload,
// plus the clock reading its base_profile() stamps as generated_at and effective_at (utc_now_iso()).
struct ParseInputs {
    std::string generated_at;            // "2026-12-07T12:00:00Z"
    std::string catalog_version;         // "20261207T120000Z"
    std::string source_snapshot_sha256;  // sha256 of the payload, hex
};

// A page the parser cannot read: a sentinel phrase or figure is missing, figures that must agree do not, a unit is
// wrong, or the bytes are not what the provider serves. type() is the exception class the Python reference raises
// at the same point ("ValueError", "UnicodeDecodeError", "InvalidOperation") and what() its message, so a failed
// refresh records the same "<type>: <message>" (describe()) as the reference.
class ParseError : public std::runtime_error {
public:
    ParseError(std::string type, const std::string& message) : std::runtime_error(message), type_(std::move(type)) {}

    // The reference raises ValueError for nearly every parse failure.
    static ParseError value_error(const std::string& message) { return {"ValueError", message}; }

    [[nodiscard]] const std::string& type() const { return type_; }
    [[nodiscard]] std::string describe() const { return type_ + ": " + what(); }

private:
    std::string type_;
};

class Parser {
public:
    virtual ~Parser() = default;

    // The profiles the provider's page states, in the reference's order. Throws ParseError for a page that cannot be
    // read and for a provider this parser does not handle.
    [[nodiscard]] virtual std::vector<RatingProfile> parse(std::string_view provider_key, std::string_view payload,
                                                           const ParseInputs& inputs) const = 0;
};

}  // namespace vh::pricebot
