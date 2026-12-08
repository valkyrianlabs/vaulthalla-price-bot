// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/models.hpp"
#include "pricebot/parser.hpp"

#include <cstddef>
#include <string_view>
#include <vector>

// The page parsers, one per provider whose prices come from a pricing page (price_bot/providers/*.py,
// build_profiles). Each takes the fetched page bytes and returns the profiles the reference returns for them, or
// throws ParseError where the reference raises.
namespace vh::pricebot::parse {

[[nodiscard]] std::vector<RatingProfile> backblaze_b2_profiles(std::string_view payload, const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> cloudflare_r2_profiles(std::string_view payload, const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> wasabi_profiles(std::string_view payload, const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> digitalocean_spaces_profiles(std::string_view payload, const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> storj_profiles(std::string_view payload, const ParseInputs& inputs);

// The Parser that runs the page parsers in this process. Provider keys are the reference's ("backblaze-b2", ...).
// A payload above kMaxPageBytes is refused before any parsing (the reference has no limit; no pricing page comes
// near it).
class InProcessParser final : public Parser {
public:
    static constexpr std::size_t kMaxPageBytes = 16u * 1024 * 1024;

    [[nodiscard]] std::vector<RatingProfile> parse(std::string_view provider_key, std::string_view payload,
                                                   const ParseInputs& inputs) const override;

    // The providers it handles, in the reference's order.
    [[nodiscard]] static const std::vector<std::string_view>& provider_keys();
};

}  // namespace vh::pricebot::parse
