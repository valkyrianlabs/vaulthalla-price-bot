// Copyright (c) 2026 Valkyrian Labs LLC
//
// Storj: price_bot/providers/storj.py. Storj's Simplified pricing (in effect since 2026-07-01) replaced the Tiered and
// Legacy plans for every account without a custom contract.
#include "common.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/scrape.hpp"
#include "pricebot/parse/text.hpp"

#include <array>

namespace vh::pricebot::parse {

namespace {

using providers::dec;

constexpr std::array<std::string_view, 2> kTiers{"Standard", "Advanced"};

// _match(pattern, cell, label=...): the decimal of group 1, the pattern searched ignoring case.
Decimal match_in(std::string_view pattern, std::string_view cell, const std::string& label) {
    return captured_decimal(Regex(pattern, RegexFlags{true, false, false}), cell,
                            "Could not parse " + label + " from " + text::repr(cell));
}

RatingProfile storj_profile(const std::string& storage_class, const ParseInputs& inputs, const Decimal& storage_gb_rate,
                            const Decimal& egress_gb_rate, std::int64_t min_days, std::int64_t min_object_bytes,
                            const Decimal& minimum_monthly) {
    build::BaseProfile spec;
    spec.provider_id = "storj";
    spec.display_name = "Storj";
    spec.region = "global";
    spec.storage_class = storage_class;
    spec.confidence_level = "high";
    spec.confidence_score = "0.88";
    spec.confidence_reasons = {"official Simplified pricing page table parsed"};
    spec.provenance = {{"source", "Storj Simplified pricing docs"}, {"minimum_monthly_usd", minimum_monthly.to_string()}};
    RatingProfile profile = build::base_profile(spec, inputs.generated_at, inputs.catalog_version, inputs.source_snapshot_sha256);

    build::MeterSpec storage = providers::billed("storage", "storage_byte_hours", "byte_hour", storage_gb_rate, "gb_month");
    storage.rounding_rule = "ceil_to_gb";
    build::MeterSpec egress = providers::billed("egress", "egress_bytes", "byte", egress_gb_rate, "gb");
    egress.rounding_rule = "ceil_to_gb";
    profile.meters = {
        {"storage", build::meter(storage)},
        {"egress", build::meter(egress)},
        {"free_operations", providers::free_operations_meter()},
    };
    profile.operation_map = providers::all_to(providers::operation_keys(), "free_operations");
    build::StorageRuleSpec rule;
    rule.min_days = min_days;
    rule.min_object_bytes = min_object_bytes;
    profile.storage_rules = {build::storage_rule(rule)};
    return profile;
}

}  // namespace

std::vector<RatingProfile> storj_profiles(std::string_view payload, const ParseInputs& inputs) {
    const std::string text = flat_text(payload);
    // Units are decimal ("1 TB = 1,000 GB") and usage is rounded up to whole GB per tier.
    require_phrases(text, {"Simplified", "1 TB = 1,000 GB", "rounded up to the nearest whole GB"});
    const Decimal minimum_monthly = decimal_after(R"(\$\s*([0-9.]+)\s*minimum monthly fee)", text, "Storj minimum monthly fee");
    const HtmlTable table = find_table(HtmlDocument::parse(payload).tables(), {kTiers.begin(), kTiers.end()}, "Storj");
    const Decimal thousand = dec("1000");
    std::vector<RatingProfile> profiles;
    for (const std::string_view tier : kTiers) {
        const std::string label = "Storj " + std::string(tier);
        const Decimal storage_tb =
            match_in(R"(\$\s*([0-9.]+)\s*/\s*TB\s*/\s*month)", table.cell("Storage cost", tier), label + " storage");
        const Decimal egress_tb = match_in(R"(\$\s*([0-9.]+)\s*/\s*TB\b)", table.cell("Egress cost", tier), label + " egress");
        const std::int64_t min_days =
            match_in(R"(([0-9]+)\s*days)", table.cell("Minimum storage duration", tier), label + " duration").to_integer();
        const Decimal min_object_kb =
            match_in(R"(([0-9]+)\s*kB)", table.cell("Minimum object size", tier), label + " minimum object");
        std::string storage_class(tier);
        for (char& c : storage_class)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        profiles.push_back(storj_profile(storage_class, inputs, storage_tb.divided_by(thousand), egress_tb.divided_by(thousand),
                                         min_days, (min_object_kb * thousand).to_integer(), minimum_monthly));
    }
    return profiles;
}

}  // namespace vh::pricebot::parse
