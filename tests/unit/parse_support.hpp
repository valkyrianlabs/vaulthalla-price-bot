// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "goldens.hpp"
#include "pricebot/json.hpp"
#include "pricebot/models.hpp"
#include "pricebot/parser.hpp"

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// The real-page fixtures and the parser goldens (tests/goldens/parsers/, written by tests/goldens/regenerate.py).
namespace vh::pricebot::test {

inline std::string read_fixture(const std::string& name) {
    return read_file(std::filesystem::path(PRICEBOT_FIXTURES_DIR) / name);
}

inline json::Value read_parser_golden(const std::string& name) { return json::parse(read_golden("parsers/" + name)); }

// bytes.replace(old, new, count): count < 0 replaces every occurrence.
inline std::string replace_bytes(std::string text, std::string_view old, std::string_view replacement, long count) {
    if (old.empty()) throw std::invalid_argument("replace_bytes: empty pattern");
    std::size_t at = 0;
    for (long done = 0; count < 0 || done < count; ++done) {
        at = text.find(old, at);
        if (at == std::string::npos) break;
        text.replace(at, old.size(), replacement);
        at += replacement.size();
    }
    return text;
}

inline std::string from_hex(std::string_view hex) {
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        throw std::invalid_argument("bad hex digit");
    };
    if (hex.size() % 2 != 0) throw std::invalid_argument("odd hex length");
    std::string out;
    for (std::size_t i = 0; i < hex.size(); i += 2) out += static_cast<char>(nibble(hex[i]) * 16 + nibble(hex[i + 1]));
    return out;
}

// The profiles as the reference's stable_json_bytes([profile_json_dict(p) for p in profiles]) writes them.
inline std::string profiles_bytes(const std::vector<RatingProfile>& profiles) {
    json::Value array = json::Value::array();
    for (const RatingProfile& profile : profiles) array.push_back(to_json(profile));
    return json::artifact_bytes(array);
}

// The inputs every golden parse got: the fixed clock and catalog version, and the payload's sha256.
inline ParseInputs parse_inputs(const std::string& sha256) {
    const json::Value inputs = read_parser_golden("inputs.json");
    return {inputs.at("generated_at").get<std::string>(), inputs.at("catalog_version").get<std::string>(), sha256};
}

}  // namespace vh::pricebot::test
