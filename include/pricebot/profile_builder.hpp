// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/models.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The reference's profile constructors (price_bot/normalizer/rating_profile.py: base_profile, meter, op_map,
// storage_rule, unverified_versioning, unsupported_versioning), with the same defaults, so a provider written against
// them produces the same profile field for field.
namespace vh::pricebot::build {

// DEFAULT_UNKNOWN_EXCLUSIONS: a profile's known_exclusions, and its confidence unknowns unless the provider names some.
[[nodiscard]] const std::vector<std::string>& default_unknown_exclusions();

struct BaseProfile {
    std::string provider_id;
    std::string display_name;
    std::string region;
    std::string storage_class;
    std::string confidence_level;
    std::string confidence_score;  // a decimal string, e.g. "0.80"
    std::vector<std::string> confidence_reasons;
    std::vector<std::string> confidence_unknowns;  // empty: default_unknown_exclusions()
    JsonObject provenance = JsonObject::object();  // provider-specific keys, beside source_snapshot_sha256
    std::optional<VersioningCapability> versioning;  // empty: unverified_versioning(display_name)
};

// base_profile(): profile_id "<provider>/<region>/<class>", generated_at = effective_at = inputs' clock reading,
// provenance.source_snapshot_sha256, empty meters and operation map.
[[nodiscard]] RatingProfile base_profile(const BaseProfile& spec, std::string_view generated_at, std::string_view catalog_version,
                                         std::string_view source_snapshot_sha256);

struct MeterSpec {
    std::string key;
    std::string meter_type;
    std::string unit;
    Decimal rate;
    std::string rate_unit;
    std::optional<std::string> billing_unit;
    std::string rounding_rule{"none"};
    std::optional<Decimal> free_tier_amount;
    std::optional<std::string> free_tier_unit;
    std::string free_tier_scope{"none"};
    JsonObject rules = JsonObject::object();
};

// meter(): one tier from 0 at `rate`.
[[nodiscard]] Meter meter(const MeterSpec& spec);

// op_map(meter_key): multiplier 1, no rules.
[[nodiscard]] OperationMapEntry op_map(std::string meter_key);

struct StorageRuleSpec {
    std::optional<std::int64_t> min_days;
    std::optional<std::int64_t> min_object_bytes;
    std::optional<std::int64_t> overhead_bytes;
    std::optional<JsonObject> retrieval_rule;
    std::optional<JsonObject> early_delete_penalty_rule;
};

[[nodiscard]] StorageRule storage_rule(const StorageRuleSpec& spec);

// supported=false, status unverified, the reference's reason sentence naming the provider.
[[nodiscard]] VersioningCapability unverified_versioning(std::string_view display_name,
                                                         std::vector<std::string> documentation_urls = {});

// supported=false, status unsupported.
[[nodiscard]] VersioningCapability unsupported_versioning(std::string reason, std::vector<std::string> documentation_urls,
                                                          std::vector<std::string> notes = {});

}  // namespace vh::pricebot::build
