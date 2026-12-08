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

// A raw AWS Price List offer fixture (tests/fixtures/aws_offers/).
inline std::string read_aws_offer(const std::string& name) {
    return read_file(std::filesystem::path(PRICEBOT_FIXTURES_DIR).parent_path() / "aws_offers" / name);
}

// regenerate.py's aws_bundle(): an AWS snapshot composed from raw offer fixtures ({region: {offer code: file}}), as
// stable_json_bytes writes it.
inline std::string aws_bundle(const json::Value& bundle) {
    json::Value regions = json::Value::object();
    for (const auto& [region, offers] : bundle.items())
        for (const auto& [code, name] : offers.items()) regions[region][code] = json::parse(read_aws_offer(name.get<std::string>()));
    return json::artifact_bytes({{"format", "vaulthalla.aws-s3-offer-extract.v1"}, {"regions", regions}});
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
