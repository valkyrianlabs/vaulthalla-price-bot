// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/decimal.hpp"
#include "pricebot/json.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// The published artifacts, field for field with the Python reference's models (price_bot/normalizer/models.py) and
// the provenance keys its refresh and publish write (providers/base.py, publish/freshness.py, db/store.py).
//
// Serialization follows the reference's model_dump(mode="json", exclude_none=True): a model field that is
// std::optional and empty is left out; a field with a default is always written. Free-form dictionaries
// (dict[str, Any] in the reference: meter and operation rules, the storage rules' retrieval and early-delete rules,
// provider-specific provenance) are kept as JSON objects, nulls included, exactly as read.
//
// Reading is stricter than the reference's pydantic models in one way: a key the model does not know is an error, not
// silently dropped, so a field missing here can never vanish from a re-serialized, re-signed artifact.
namespace vh::pricebot {

using JsonObject = json::Value;  // always a JSON object

struct ProviderInfo {
    std::string id;
    std::string display_name;
    std::string api_family{"s3-compatible"};
};

struct ProfileScope {
    std::string region;
    std::string storage_class;
    std::string currency{"USD"};
};

struct Confidence {
    std::string level;
    Decimal score;
    std::vector<std::string> reasons;
    // While a provider's source is failing, [0] is the stale-rates sentence (publish/freshness.py, stale_note).
    std::vector<std::string> unknowns;
};

struct Integrity {
    std::string content_sha256;
    std::string signature_alg{"Ed25519"};
    std::string signature_ref;
};

struct RateTier {
    Decimal tier_start;
    std::optional<Decimal> tier_end;
    Decimal rate;
    std::string rate_unit;
};

struct Meter {
    std::string meter_key;
    std::string meter_type;
    std::string unit;
    std::optional<std::string> billing_unit;
    std::string rounding_rule{"none"};
    std::optional<Decimal> free_tier_amount;
    std::optional<std::string> free_tier_unit;
    std::string free_tier_scope{"none"};
    std::vector<RateTier> tiers;
    JsonObject rules = JsonObject::object();
};

struct OperationMapEntry {
    std::string meter_key;
    Decimal multiplier = Decimal::from_integer(1);
    JsonObject rules = JsonObject::object();
};

struct StorageRule {
    std::optional<std::int64_t> minimum_storage_duration_days;
    std::optional<std::int64_t> minimum_billable_object_size_bytes;
    std::optional<std::int64_t> metadata_overhead_bytes_per_object;
    std::optional<JsonObject> early_delete_penalty_rule;
    std::optional<JsonObject> retrieval_rule;
};

enum class VersioningStatus { supported, unsupported, unverified };

struct VersioningCapability {
    bool supported{false};
    VersioningStatus status{VersioningStatus::unverified};
    std::optional<std::string> reason;
    std::optional<std::string> noncurrent_storage_billing;
    std::optional<std::string> delete_marker_billing;
    std::optional<bool> noncurrent_expiration_lifecycle;
    std::optional<bool> lifecycle_expiration_request_charge;
    std::optional<std::int64_t> minimum_storage_duration_days;
    std::optional<std::int64_t> minimum_billable_object_size_bytes;
    std::optional<bool> irreversible_enable;
    std::vector<std::string> documentation_urls;
    std::vector<std::string> notes;
};

// provenance.source_mode: where a profile's rates came from. Only live and manual profiles are published.
enum class SourceMode { live, fixture, manual };

enum class AttemptStatus { succeeded, failed };

// provenance.latest_attempt: the outcome of the provider's most recent live fetch, set at publish time.
struct LatestAttempt {
    AttemptStatus status{AttemptStatus::succeeded};
    std::string attempted_at;
    std::optional<std::string> failing_since;  // failed only: the first of the consecutive failed attempts
    std::optional<std::string> error;          // failed only: the latest error, "<Type>: <message>"
};

// provenance is a dictionary in the reference, so presence and null are distinct (a manual profile carries
// "source_snapshot_sha256": null; it has no retrieved_at at all). The keys every profile's freshness depends on are
// typed; whatever else a provider records (AWS offer versions and SKUs, documented constants, ...) is kept in `extra`.
struct Provenance {
    std::optional<SourceMode> source_mode;
    std::optional<std::string> retrieved_at;  // live: when the rates were fetched
    std::optional<std::string> source_url;    // live: what was fetched
    // Outer: key present. Inner: null (manual profiles) or the sha256 of the fetched payload.
    std::optional<std::optional<std::string>> source_snapshot_sha256;
    std::optional<LatestAttempt> latest_attempt;
    JsonObject extra = JsonObject::object();
};

inline constexpr std::string_view kRatingProfileKind = "vaulthalla.rating_profile";
inline constexpr std::string_view kManifestKind = "vaulthalla.price_manifest";

struct RatingProfile {
    std::string schema_version{"1.0"};
    std::string profile_id;
    std::string catalog_version;
    std::string generated_at;
    std::string effective_at;
    std::optional<std::string> expires_at;  // set at publish time: generated_at of the publish + 72 hours
    ProviderInfo provider;
    ProfileScope scope;
    Confidence confidence;
    std::map<std::string, OperationMapEntry> operation_map;
    std::map<std::string, Meter> meters;
    std::vector<StorageRule> storage_rules;
    std::vector<std::string> known_exclusions;
    Provenance provenance;
    std::optional<VersioningCapability> versioning;
    Integrity integrity;
};

struct ManifestProfileRef {
    std::string profile_id;
    std::string provider;
    std::string region;
    std::string storage_class;
    std::string currency;
    std::string href;
    std::string sha256;
    std::string signature;
    std::string confidence_level;
    std::string effective_at;
    std::optional<std::string> expires_at;
};

// The reference's manifest less two parts the server never reads (vaulthalla-server#547): `full_catalog` (the
// zstd-compressed catalog/full.json.zst) and `schemas` (pydantic JSON schemas of the Python models). The C++ publisher
// writes neither, and reading a manifest that carries them is an error like any other unknown key.
struct Manifest {
    std::string schema_version{"1.0"};
    std::string catalog_version;
    std::string generated_at;
    std::int64_t profile_count{0};
    std::vector<ManifestProfileRef> profiles;
    std::optional<std::string> profile_signing_key{};
    Integrity integrity;
};

// A JSON document that does not match the model (missing, unknown or mistyped field). The message names the field.
class ModelError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

[[nodiscard]] RatingProfile rating_profile_from_json(const json::Value& value);
[[nodiscard]] json::Value to_json(const RatingProfile& profile);
[[nodiscard]] Manifest manifest_from_json(const json::Value& value);
[[nodiscard]] json::Value to_json(const Manifest& manifest);

// Artifact bytes, as the reference publishes them (stable JSON plus "\n").
[[nodiscard]] RatingProfile parse_rating_profile(std::string_view bytes);
[[nodiscard]] std::string rating_profile_bytes(const RatingProfile& profile);
[[nodiscard]] Manifest parse_manifest(std::string_view bytes);
[[nodiscard]] std::string manifest_bytes(const Manifest& manifest);

// The bytes integrity.content_sha256 is computed over: the profile with integrity.content_sha256 and
// integrity.signature_ref blanked (the reference's profile_json_bytes(blank_integrity=True)).
[[nodiscard]] std::string rating_profile_hash_bytes(const RatingProfile& profile);

// The bytes a manifest's integrity.content_sha256 is computed over: the manifest with integrity.content_sha256 and
// integrity.signature_ref blanked (the reference's publisher dumps it once that way, hashes, and dumps again).
[[nodiscard]] std::string manifest_hash_bytes(const Manifest& manifest);

[[nodiscard]] json::Value to_json(const LatestAttempt& attempt);
[[nodiscard]] LatestAttempt latest_attempt_from_json(const json::Value& value);

[[nodiscard]] std::string_view to_string(SourceMode mode);
[[nodiscard]] std::string_view to_string(AttemptStatus status);
[[nodiscard]] std::string_view to_string(VersioningStatus status);

}  // namespace vh::pricebot
