// Copyright (c) 2026 Valkyrian Labs LLC
//
// DigitalOcean Spaces: price_bot/providers/digitalocean_spaces.py. The pricing docs page is served as Markdown.
#include "common.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/scrape.hpp"
#include "pricebot/parse/text.hpp"

#include <limits>

namespace vh::pricebot::parse {

namespace {

using providers::dec;

// Patterns run on the page text with whitespace collapsed. Markdown emphasis ("**Storage:**") or HTML elements may
// sit between a label and its figure, hence the [*:\s]* gaps.
constexpr std::string_view kBaseFee = R"(Standard Storage subscription is\s*\$\s*([0-9.]+)\s*per month)";
constexpr std::string_view kIncludedStorage = R"(subscription includes\s*([0-9,]+)\s*GiB of storage)";
constexpr std::string_view kStorage = R"(Additional storage beyond this allotment costs\s*\$\s*([0-9.]+)\s*per GiB per month)";
constexpr std::string_view kIncludedEgress = R"(subscriptions include\s*([0-9,]+)\s*GiB of outbound data transfer)";
constexpr std::string_view kEgress = R"(Additional outbound transfer is\s*\$\s*([0-9.]+)\s*per GiB)";
constexpr std::string_view kColdStorage = R"(Storage[*:\s]*\$\s*([0-9.]+)\s*per GiB per month)";
constexpr std::string_view kColdRetrieval = R"(Retrieval[*:\s]*\$\s*([0-9.]+)\s*per GiB retrieved)";
constexpr std::string_view kColdMinDays = R"(([0-9]+)-day minimum retention)";
constexpr std::string_view kColdMinObjectKib = R"(smaller than\s*([0-9]+)\s*KiB are billed as)";
constexpr std::string_view kColdMinReadKib = R"(([0-9]+)\s*KiB minimum retrieval charge)";

// _number(): an integral figure without its decimal places ("250"), any other as it is.
std::string number(const Decimal& value) {
    return value.is_integral() ? std::to_string(value.to_integer()) : value.to_string();
}

// int(value) * 1024
std::int64_t kib_to_bytes(const Decimal& kib, std::string_view label) {
    const std::int64_t value = kib.to_integer();
    if (value > std::numeric_limits<std::int64_t>::max() / 1024 || value < std::numeric_limits<std::int64_t>::min() / 1024)
        throw ParseError::value_error(std::string(label) + ": " + kib.to_string() + " KiB is too large");
    return value * 1024;
}

RatingProfile standard_profile(const ParseInputs& inputs, const Decimal& base_fee, const Decimal& storage, const Decimal& egress,
                               const Decimal& included_storage, const Decimal& included_egress) {
    build::BaseProfile spec;
    spec.provider_id = "digitalocean-spaces";
    spec.display_name = "DigitalOcean Spaces";
    spec.region = "global";
    spec.storage_class = "standard";
    spec.confidence_level = "high";
    spec.confidence_score = "0.90";
    spec.confidence_reasons = {"official pricing docs (Markdown) parser sentinels passed"};
    spec.provenance = {{"source", "DigitalOcean Spaces pricing docs"}};
    RatingProfile profile = build::base_profile(spec, inputs.generated_at, inputs.catalog_version, inputs.source_snapshot_sha256);

    build::MeterSpec storage_meter = providers::billed("storage", "storage_byte_hours", "byte_hour", storage, "gib_month");
    storage_meter.free_tier_amount = dec(number(included_storage));
    storage_meter.free_tier_unit = "gib_month";
    storage_meter.free_tier_scope = "account_month";
    build::MeterSpec egress_meter = providers::billed("egress", "egress_bytes", "byte", egress, "gib");
    egress_meter.free_tier_amount = dec(number(included_egress));
    egress_meter.free_tier_unit = "gib";
    egress_meter.free_tier_scope = "account_month";
    profile.meters = {
        {"subscription", build::meter(providers::billed("subscription", "fixed_monthly", "month", base_fee, "month"))},
        {"storage", build::meter(storage_meter)},
        {"egress", build::meter(egress_meter)},
        {"free_operations", providers::free_operations_meter()},
    };
    profile.operation_map = providers::all_to(providers::operation_keys(), "free_operations");
    return profile;
}

RatingProfile cold_profile(const ParseInputs& inputs, const Decimal& storage, const Decimal& retrieval, const Decimal& egress,
                           std::int64_t min_days, std::int64_t min_object_bytes, std::int64_t min_read_bytes) {
    build::BaseProfile spec;
    spec.provider_id = "digitalocean-spaces";
    spec.display_name = "DigitalOcean Spaces";
    spec.region = "global";
    spec.storage_class = "cold";
    spec.confidence_level = "high";
    spec.confidence_score = "0.85";
    spec.confidence_reasons = {"official pricing docs (Markdown) parser sentinels passed"};
    spec.confidence_unknowns = {
        "retrieval up to the month's average daily Cold Storage usage is free; not modeled",
        "the first 250 GiB-days of early deletion each month are free; not modeled",
        "whether Cold Storage egress draws on the subscription's shared transfer allowance",
    };
    spec.provenance = {{"source", "DigitalOcean Spaces pricing docs (Spaces Cold Storage)"}};
    RatingProfile profile = build::base_profile(spec, inputs.generated_at, inputs.catalog_version, inputs.source_snapshot_sha256);

    const JsonObject retrieval_rule = {{"minimum_retrieval_object_size_bytes", min_read_bytes}};
    build::MeterSpec retrieval_meter = providers::billed("retrieval", "retrieval_bytes", "byte", retrieval, "gib");
    retrieval_meter.rules = retrieval_rule;
    profile.meters = {
        {"storage", build::meter(providers::billed("storage", "storage_byte_hours", "byte_hour", storage, "gib_month"))},
        {"retrieval", build::meter(retrieval_meter)},
        // "Bandwidth pricing applies to both Spaces Standard Storage and Spaces Cold Storage."
        {"egress", build::meter(providers::billed("egress", "egress_bytes", "byte", egress, "gib"))},
        {"free_operations", providers::free_operations_meter()},
    };
    profile.operation_map = providers::all_to(providers::operation_keys(), "free_operations");
    build::StorageRuleSpec rule;
    rule.min_days = min_days;
    rule.min_object_bytes = min_object_bytes;
    rule.retrieval_rule = retrieval_rule;
    profile.storage_rules = {build::storage_rule(rule)};
    return profile;
}

}  // namespace

std::vector<RatingProfile> digitalocean_spaces_profiles(std::string_view payload, const ParseInputs& inputs) {
    const std::string text = flat_text(payload);
    require_phrases(text, {"Spaces", "Spaces Cold Storage", "Inbound bandwidth"});
    // Cold Storage figures are read only from their own section, so the Standard storage sentence can never be taken
    // for them. The reference finds the section in text.lower() and cuts text at that code point offset.
    const std::string lowered = text::lower(text);
    const auto found = lowered.rfind("spaces cold storage is");
    if (found == std::string::npos) throw ParseError::value_error("DigitalOcean Spaces Cold Storage section not found");
    const std::size_t cut = text::byte_offset(text, text::code_point_count(std::string_view(lowered).substr(0, found)));
    const std::string_view standard_text = std::string_view(text).substr(0, cut);
    const std::string_view cold_text = std::string_view(text).substr(cut);

    const Decimal base_fee = decimal_after(kBaseFee, standard_text, "DO subscription");
    const Decimal included_storage = decimal_after(kIncludedStorage, standard_text, "DO included storage");
    const Decimal storage = decimal_after(kStorage, standard_text, "DO storage");
    const Decimal included_egress = decimal_after(kIncludedEgress, standard_text, "DO included transfer");
    const Decimal egress = decimal_after(kEgress, standard_text, "DO egress");
    const Decimal cold_storage = decimal_after(kColdStorage, cold_text, "DO cold storage");
    const Decimal retrieval = decimal_after(kColdRetrieval, cold_text, "DO cold retrieval");
    const std::int64_t cold_min_days = decimal_after(kColdMinDays, cold_text, "DO cold minimum days").to_integer();
    const std::int64_t cold_min_object =
        kib_to_bytes(decimal_after(kColdMinObjectKib, cold_text, "DO cold min object"), "DO cold min object");
    const std::int64_t cold_min_read =
        kib_to_bytes(decimal_after(kColdMinReadKib, cold_text, "DO cold min read"), "DO cold min read");
    return {
        standard_profile(inputs, base_fee, storage, egress, included_storage, included_egress),
        cold_profile(inputs, cold_storage, retrieval, egress, cold_min_days, cold_min_object, cold_min_read),
    };
}

}  // namespace vh::pricebot::parse
