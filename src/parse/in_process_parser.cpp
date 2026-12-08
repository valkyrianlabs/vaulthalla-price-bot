// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/html.hpp"
#include "pricebot/parse/regex.hpp"

#include <array>
#include <utility>

namespace vh::pricebot::parse {

namespace {

using PageParser = std::vector<RatingProfile> (*)(std::string_view, const ParseInputs&);

// In the reference's order (price_bot/providers/__init__.py, all_fetchers).
constexpr std::array<std::pair<std::string_view, PageParser>, 5> kPageParsers{{
    {"cloudflare-r2", &cloudflare_r2_profiles},
    {"wasabi", &wasabi_profiles},
    {"backblaze-b2", &backblaze_b2_profiles},
    {"digitalocean-spaces", &digitalocean_spaces_profiles},
    {"storj", &storj_profiles},
}};

}  // namespace

const std::vector<std::string_view>& InProcessParser::provider_keys() {
    static const std::vector<std::string_view> keys = [] {
        std::vector<std::string_view> out;
        for (const auto& [key, parser] : kPageParsers) out.push_back(key);
        return out;
    }();
    return keys;
}

std::vector<RatingProfile> InProcessParser::parse(std::string_view provider_key, std::string_view payload,
                                                  const ParseInputs& inputs) const {
    if (payload.size() > kMaxPageBytes) {
        throw ParseError::value_error("pricing page of " + std::to_string(payload.size()) + " bytes exceeds the " +
                                      std::to_string(kMaxPageBytes) + "-byte limit");
    }
    for (const auto& [key, parser] : kPageParsers) {
        if (key != provider_key) continue;
        try {
            return parser(payload, inputs);
        } catch (const DecimalError& error) {
            // A figure beyond what the exact decimal holds (more than 28 significant digits after arithmetic, or an
            // integer beyond 64 bits), where the reference would round or carry a big integer.
            throw ParseError("DecimalError", error.what());
        } catch (const RegexError& error) {
            throw ParseError("RegexError", error.what());
        }
    }
    throw ParseError::value_error("no page parser for provider " + std::string(provider_key));
}

}  // namespace vh::pricebot::parse
