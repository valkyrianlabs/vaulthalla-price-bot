// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/profile_builder.hpp"

#include <utility>

namespace vh::pricebot::build {

const std::vector<std::string>& default_unknown_exclusions() {
    static const std::vector<std::string> exclusions{
        "taxes",
        "enterprise discounts",
        "account-wide free-tier usage outside Vaulthalla",
        "promotional credits",
        "provider invoice rounding",
        "provider-specific private deals",
        "destination-specific egress exceptions",
    };
    return exclusions;
}

RatingProfile base_profile(const BaseProfile& spec, std::string_view generated_at, std::string_view catalog_version,
                           std::string_view source_snapshot_sha256) {
    RatingProfile profile;
    profile.profile_id = spec.provider_id + "/" + spec.region + "/" + spec.storage_class;
    profile.catalog_version = std::string(catalog_version);
    profile.generated_at = std::string(generated_at);
    profile.effective_at = std::string(generated_at);
    profile.provider.id = spec.provider_id;
    profile.provider.display_name = spec.display_name;
    profile.scope.region = spec.region;
    profile.scope.storage_class = spec.storage_class;
    profile.confidence.level = spec.confidence_level;
    profile.confidence.score = Decimal::parse(spec.confidence_score);
    profile.confidence.reasons = spec.confidence_reasons;
    profile.confidence.unknowns = spec.confidence_unknowns.empty() ? default_unknown_exclusions() : spec.confidence_unknowns;
    profile.known_exclusions = default_unknown_exclusions();
    profile.provenance.source_snapshot_sha256 = std::optional<std::string>(std::string(source_snapshot_sha256));
    profile.provenance.extra = spec.provenance;
    profile.versioning = spec.versioning ? *spec.versioning : unverified_versioning(spec.display_name);
    return profile;
}

Meter meter(const MeterSpec& spec) {
    Meter out;
    out.meter_key = spec.key;
    out.meter_type = spec.meter_type;
    out.unit = spec.unit;
    out.billing_unit = spec.billing_unit;
    out.rounding_rule = spec.rounding_rule;
    out.free_tier_amount = spec.free_tier_amount;
    out.free_tier_unit = spec.free_tier_unit;
    out.free_tier_scope = spec.free_tier_scope;
    out.tiers.push_back(RateTier{Decimal::parse("0"), std::nullopt, spec.rate, spec.rate_unit});
    out.rules = spec.rules;
    return out;
}

OperationMapEntry op_map(std::string meter_key) {
    OperationMapEntry out;
    out.meter_key = std::move(meter_key);
    return out;
}

StorageRule storage_rule(const StorageRuleSpec& spec) {
    StorageRule out;
    out.minimum_storage_duration_days = spec.min_days;
    out.minimum_billable_object_size_bytes = spec.min_object_bytes;
    out.metadata_overhead_bytes_per_object = spec.overhead_bytes;
    out.retrieval_rule = spec.retrieval_rule;
    out.early_delete_penalty_rule = spec.early_delete_penalty_rule;
    return out;
}

VersioningCapability unverified_versioning(std::string_view display_name, std::vector<std::string> documentation_urls) {
    VersioningCapability out;
    out.supported = false;
    out.status = VersioningStatus::unverified;
    out.reason = "price-bot has not verified " + std::string(display_name) +
                 " object versioning billing semantics; treat noncurrent-version and delete-marker cost as unknown";
    out.documentation_urls = std::move(documentation_urls);
    return out;
}

VersioningCapability unsupported_versioning(std::string reason, std::vector<std::string> documentation_urls,
                                            std::vector<std::string> notes) {
    VersioningCapability out;
    out.supported = false;
    out.status = VersioningStatus::unsupported;
    out.reason = std::move(reason);
    out.documentation_urls = std::move(documentation_urls);
    out.notes = std::move(notes);
    return out;
}

}  // namespace vh::pricebot::build
