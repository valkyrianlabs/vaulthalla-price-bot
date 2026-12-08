// Copyright (c) 2026 Valkyrian Labs LLC
//
// The manual providers: price_bot/providers/{minio,ceph,other}.py with ManualProviderFetcher.manual_profiles
// (price_bot/providers/base.py). Self-hosted or operator-defined storage has no public price list, so each provider
// publishes one profile with no meters that says the operator must supply costs.
#include "common.hpp"
#include "pricebot/parse/providers.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vh::pricebot::parse {

namespace {

struct ManualSpec {
    std::string provider_id;
    std::string display_name;
    std::optional<std::string> documentation_url;
    std::string confidence_score;
    std::vector<std::string> confidence_reasons;
    std::vector<std::string> confidence_unknowns;
    std::string provider_type;
};

// build_manual_profiles(catalog_version), then manual_profiles' source_mode and documentation_url.
std::vector<RatingProfile> manual_profile(ManualSpec manual, const ParseInputs& inputs) {
    build::BaseProfile spec;
    spec.provider_id = std::move(manual.provider_id);
    spec.display_name = std::move(manual.display_name);
    spec.region = "operator";
    spec.storage_class = "manual";
    spec.confidence_level = "low";
    spec.confidence_score = std::move(manual.confidence_score);
    spec.confidence_reasons = std::move(manual.confidence_reasons);
    spec.confidence_unknowns = std::move(manual.confidence_unknowns);
    spec.provenance = {{"provider_type", manual.provider_type}, {"manual_required", true}};
    RatingProfile profile = build::base_profile(spec, inputs.generated_at, inputs.catalog_version, "");
    profile.provenance.source_snapshot_sha256 = std::optional<std::string>{};  // None: nothing was fetched
    profile.provenance.source_mode = SourceMode::manual;
    if (manual.documentation_url) profile.provenance.extra["documentation_url"] = *manual.documentation_url;
    return {std::move(profile)};
}

}  // namespace

std::vector<RatingProfile> minio_profiles(const ParseInputs& inputs) {
    // AIStor/enterprise subscriptions are support plans, not metered storage.
    return manual_profile({"minio",
                           "MinIO",
                           "https://min.io/pricing",
                           "0.20",
                           {"self-hosted software: the operator supplies all costs"},
                           {"operator storage cost", "operator egress cost", "operator request cost", "support subscription allocation"},
                           "self_hosted"},
                          inputs);
}

std::vector<RatingProfile> ceph_profiles(const ParseInputs& inputs) {
    return manual_profile({"ceph",
                           "Ceph Object Gateway",
                           "https://docs.ceph.com/en/latest/radosgw/",
                           "0.20",
                           {"self-hosted infrastructure: the operator supplies all costs"},
                           {"operator storage cost", "operator egress cost", "operator request cost"},
                           "self_hosted"},
                          inputs);
}

std::vector<RatingProfile> other_profiles(const ParseInputs& inputs) {
    return manual_profile({"other",
                           "Other S3-compatible",
                           std::nullopt,
                           "0.10",
                           {"manual profile required for unknown provider"},
                           {"all provider-specific rates and billing rules"},
                           "manual"},
                          inputs);
}

}  // namespace vh::pricebot::parse
