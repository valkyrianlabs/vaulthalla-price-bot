// Copyright (c) 2026 Valkyrian Labs LLC
//
// Wasabi: price_bot/providers/wasabi.py.
#include "common.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/scrape.hpp"
#include "pricebot/parse/text.hpp"

namespace vh::pricebot::parse {

namespace {

constexpr std::string_view kPayg = "Pay as You Go";

// The Pay as You Go price is stated on its plan card ("Starting at" / "$7.99" / "TB/month" are separate elements) and
// in the calculator blurb; every place that matches must agree with each other and with the comparison table.
const std::vector<std::string_view> kStoragePatterns{
    R"(Pay as You Go(?:(?!Reserved Capacity|\$).){0,300}?Starting at\s*\$\s*([0-9.]+)\s*/?\s*TB\s*/\s*month)",
    R"(starting at \$\s*([0-9.]+)\s*per\s*TB\s*/\s*month)",
};

// _int_in(cell, pattern, label=...): int(group 1), the pattern searched ignoring case.
std::int64_t int_in(std::string_view cell, std::string_view pattern, std::string_view label) {
    const Regex regex(pattern, RegexFlags{true, false, false});
    const auto match = regex.search(cell);
    if (!match) throw ParseError::value_error("Could not parse " + std::string(label) + " from " + text::repr(cell));
    return integer_from_capture(match->group(1).value_or(""), label);
}

}  // namespace

std::vector<RatingProfile> wasabi_profiles(std::string_view payload, const ParseInputs& inputs) {
    const std::string text = flat_text(payload);
    require_phrases(text, {"Wasabi", "No fees for egress or API requests"});
    const HtmlTable table = find_table(HtmlDocument::parse(payload).tables(), {kPayg}, "Wasabi");

    const Decimal card_price = agreeing_decimal(kStoragePatterns, text, "Wasabi Pay as You Go TB-month");
    const Decimal table_price = price_in(table.cell("Price per TB", kPayg), "Wasabi table price per TB");
    if (card_price != table_price) {
        throw ParseError::value_error("Wasabi plan card ($" + card_price.to_string() + ") and comparison table ($" +
                                      table_price.to_string() + ") disagree");
    }
    if (!price_in(table.cell("Egress & API fees", kPayg), "Wasabi egress & API fees").is_zero())
        throw ParseError::value_error("Wasabi comparison table no longer lists egress and API fees as $0");
    const std::int64_t min_days =
        int_in(table.cell("Minimum storage duration", kPayg), R"(([0-9]+)\s*days)", "minimum duration");
    const Decimal min_tb = Decimal::from_integer(
        int_in(table.cell("Minimum monthly charge", kPayg), R"(tied to\s*([0-9]+)\s*TB)", "minimum monthly storage"));

    build::BaseProfile spec;
    spec.provider_id = "wasabi";
    spec.display_name = "Wasabi";
    spec.region = "global";
    spec.storage_class = "pay-as-you-go";
    spec.confidence_level = "medium-high";
    spec.confidence_score = "0.80";
    spec.confidence_reasons = {"official pricing page: plan card and comparison table agree"};
    spec.confidence_unknowns = {
        "regional variations / contractual plans",
        "reserved capacity (RCS) pricing is quoted per contract and not modeled",
        "the free-egress fair-use policy in the pricing FAQ is not modeled",
    };
    // "Minimum monthly charge: tied to 1 TB active storage per account", and Pay as You Go bills nothing but storage,
    // so the floor is that much storage at the TB rate.
    spec.provenance = {
        {"source", "Wasabi pricing page"},
        {"minimum_billable_storage_tb", min_tb.to_string()},
        {"minimum_monthly_usd", (card_price * min_tb).to_string()},
    };
    RatingProfile profile = build::base_profile(spec, inputs.generated_at, inputs.catalog_version, inputs.source_snapshot_sha256);
    profile.meters = {
        {"storage", build::meter(providers::billed("storage", "storage_byte_hours", "byte_hour", card_price, "tb_month"))},
        {"egress", build::meter(providers::billed("egress", "egress_bytes", "byte", providers::dec("0"), "gb"))},
        {"free_operations", providers::free_operations_meter()},
    };
    profile.operation_map = providers::all_to(providers::operation_keys(), "free_operations");
    build::StorageRuleSpec rule;
    rule.min_days = min_days;
    profile.storage_rules = {build::storage_rule(rule)};
    return {profile};
}

}  // namespace vh::pricebot::parse
