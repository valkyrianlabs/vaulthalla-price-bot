// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/models.hpp"

#include <array>
#include <cstddef>
#include <limits>
#include <set>
#include <utility>

namespace vh::pricebot {

namespace models_detail {

template <typename Enum, std::size_t N>
struct EnumNames {
    std::array<std::pair<Enum, std::string_view>, N> names;

    [[nodiscard]] std::string_view name(Enum value) const {
        for (const auto& [candidate, text] : names)
            if (candidate == value) return text;
        throw std::logic_error("unnamed enum value");
    }

    [[nodiscard]] std::optional<Enum> find(std::string_view text) const {
        for (const auto& [candidate, name] : names)
            if (name == text) return candidate;
        return std::nullopt;
    }

    [[nodiscard]] std::string choices() const {
        std::string out;
        for (const auto& [candidate, text] : names) out += (out.empty() ? "" : ", ") + std::string(text);
        return out;
    }
};

constexpr EnumNames<SourceMode, 3> kSourceModes{{{
    {SourceMode::live, "live"},
    {SourceMode::fixture, "fixture"},
    {SourceMode::manual, "manual"},
}}};
constexpr EnumNames<AttemptStatus, 2> kAttemptStatuses{{{
    {AttemptStatus::succeeded, "succeeded"},
    {AttemptStatus::failed, "failed"},
}}};
constexpr EnumNames<VersioningStatus, 3> kVersioningStatuses{{{
    {VersioningStatus::supported, "supported"},
    {VersioningStatus::unsupported, "unsupported"},
    {VersioningStatus::unverified, "unverified"},
}}};

// Reads one JSON object into a model the way the reference's pydantic model would (a field with a default may be
// absent; an Optional field may be absent or null; a required field must be present and not null), and refuses any
// key the model does not read (see models.hpp).
class ObjectReader {
public:
    ObjectReader(const json::Value& value, std::string path) : value_(value), path_(std::move(path)) {
        if (!value_.is_object()) throw ModelError(path_ + ": expected an object");
    }

    [[nodiscard]] std::string path(std::string_view key) const { return path_ + "." + std::string(key); }

    // The value at key, or nullptr if absent. Marks the key as read.
    [[nodiscard]] const json::Value* find(std::string_view key) {
        const auto it = value_.find(key);
        if (it == value_.end()) return nullptr;
        read_.emplace(key);
        return &*it;
    }

    [[nodiscard]] const json::Value& required(std::string_view key) {
        const json::Value* value = find(key);
        if (value == nullptr) throw ModelError(path(key) + ": required field missing");
        if (value->is_null()) throw ModelError(path(key) + ": must not be null");
        return *value;
    }

    // Present and not null, or nullptr. For Optional fields and fields with defaults.
    [[nodiscard]] const json::Value* optional(std::string_view key, bool null_allowed) {
        const json::Value* value = find(key);
        if (value != nullptr && value->is_null()) {
            if (!null_allowed) throw ModelError(path(key) + ": must not be null");
            return nullptr;
        }
        return value;
    }

    [[nodiscard]] std::string string(std::string_view key) { return as_string(required(key), path(key)); }
    [[nodiscard]] std::string string_or(std::string_view key, std::string fallback) {
        const json::Value* value = optional(key, false);
        return value == nullptr ? std::move(fallback) : as_string(*value, path(key));
    }
    [[nodiscard]] std::optional<std::string> optional_string(std::string_view key) {
        const json::Value* value = optional(key, true);
        if (value == nullptr) return std::nullopt;
        return as_string(*value, path(key));
    }

    [[nodiscard]] Decimal decimal(std::string_view key) { return as_decimal(required(key), path(key)); }
    [[nodiscard]] Decimal decimal_or(std::string_view key, const Decimal& fallback) {
        const json::Value* value = optional(key, false);
        return value == nullptr ? fallback : as_decimal(*value, path(key));
    }
    [[nodiscard]] std::optional<Decimal> optional_decimal(std::string_view key) {
        const json::Value* value = optional(key, true);
        if (value == nullptr) return std::nullopt;
        return as_decimal(*value, path(key));
    }

    [[nodiscard]] std::int64_t integer(std::string_view key) { return as_integer(required(key), path(key)); }
    [[nodiscard]] std::optional<std::int64_t> optional_integer(std::string_view key) {
        const json::Value* value = optional(key, true);
        if (value == nullptr) return std::nullopt;
        return as_integer(*value, path(key));
    }

    [[nodiscard]] bool boolean(std::string_view key) { return as_boolean(required(key), path(key)); }
    [[nodiscard]] std::optional<bool> optional_boolean(std::string_view key) {
        const json::Value* value = optional(key, true);
        if (value == nullptr) return std::nullopt;
        return as_boolean(*value, path(key));
    }

    [[nodiscard]] std::vector<std::string> strings_or_empty(std::string_view key) {
        const json::Value* value = optional(key, false);
        std::vector<std::string> out;
        if (value == nullptr) return out;
        if (!value->is_array()) throw ModelError(path(key) + ": expected an array of strings");
        for (std::size_t i = 0; i < value->size(); ++i)
            out.push_back(as_string((*value)[i], path(key) + "[" + std::to_string(i) + "]"));
        return out;
    }

    [[nodiscard]] JsonObject object_or_empty(std::string_view key) {
        const json::Value* value = optional(key, false);
        if (value == nullptr) return JsonObject::object();
        return as_object(*value, path(key));
    }
    [[nodiscard]] std::optional<JsonObject> optional_object(std::string_view key) {
        const json::Value* value = optional(key, true);
        if (value == nullptr) return std::nullopt;
        return as_object(*value, path(key));
    }

    // Throws for any key nothing read.
    void finish() const {
        for (auto it = value_.begin(); it != value_.end(); ++it)
            if (!read_.contains(it.key())) throw ModelError(path(it.key()) + ": unknown field");
    }

    static std::string as_string(const json::Value& value, const std::string& where) {
        if (!value.is_string()) throw ModelError(where + ": expected a string");
        return value.get<std::string>();
    }

    static Decimal as_decimal(const json::Value& value, const std::string& where) {
        if (!value.is_string()) throw ModelError(where + ": expected a decimal string");
        try {
            return Decimal::parse(value.get_ref<const std::string&>());
        } catch (const DecimalError& error) {
            throw ModelError(where + ": " + error.what());
        }
    }

    static std::int64_t as_integer(const json::Value& value, const std::string& where) {
        if (value.is_number_unsigned()) {
            const auto unsigned_value = value.get<std::uint64_t>();
            if (unsigned_value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                throw ModelError(where + ": integer out of range");
            return static_cast<std::int64_t>(unsigned_value);
        }
        if (!value.is_number_integer()) throw ModelError(where + ": expected an integer");
        return value.get<std::int64_t>();
    }

    static bool as_boolean(const json::Value& value, const std::string& where) {
        if (!value.is_boolean()) throw ModelError(where + ": expected true or false");
        return value.get<bool>();
    }

    static JsonObject as_object(const json::Value& value, const std::string& where) {
        if (!value.is_object()) throw ModelError(where + ": expected an object");
        return value;
    }

    template <typename Enum, std::size_t N>
    static Enum as_enum(const json::Value& value, const std::string& where, const EnumNames<Enum, N>& names) {
        const auto found = names.find(as_string(value, where));
        if (!found) throw ModelError(where + ": expected one of " + names.choices());
        return *found;
    }

private:
    const json::Value& value_;
    std::string path_;
    std::set<std::string, std::less<>> read_;
};

// ── readers ─────────────────────────────────────────────────────────────────────────────────────────────────────

ProviderInfo read_provider(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    ProviderInfo out;
    out.id = r.string("id");
    out.display_name = r.string("display_name");
    out.api_family = r.string_or("api_family", out.api_family);
    r.finish();
    return out;
}

ProfileScope read_scope(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    ProfileScope out;
    out.region = r.string("region");
    out.storage_class = r.string("storage_class");
    out.currency = r.string_or("currency", out.currency);
    r.finish();
    return out;
}

Confidence read_confidence(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    Confidence out;
    out.level = r.string("level");
    out.score = r.decimal("score");
    out.reasons = r.strings_or_empty("reasons");
    out.unknowns = r.strings_or_empty("unknowns");
    r.finish();
    return out;
}

Integrity read_integrity(const json::Value* value, const std::string& path) {
    Integrity out;
    if (value == nullptr) return out;
    ObjectReader r(*value, path);
    out.content_sha256 = r.string_or("content_sha256", out.content_sha256);
    out.signature_alg = r.string_or("signature_alg", out.signature_alg);
    out.signature_ref = r.string_or("signature_ref", out.signature_ref);
    r.finish();
    return out;
}

RateTier read_tier(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    RateTier out;
    out.tier_start = r.decimal_or("tier_start", out.tier_start);
    out.tier_end = r.optional_decimal("tier_end");
    out.rate = r.decimal("rate");
    out.rate_unit = r.string("rate_unit");
    r.finish();
    return out;
}

Meter read_meter(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    Meter out;
    out.meter_key = r.string("meter_key");
    out.meter_type = r.string("meter_type");
    out.unit = r.string("unit");
    out.billing_unit = r.optional_string("billing_unit");
    out.rounding_rule = r.string_or("rounding_rule", out.rounding_rule);
    out.free_tier_amount = r.optional_decimal("free_tier_amount");
    out.free_tier_unit = r.optional_string("free_tier_unit");
    out.free_tier_scope = r.string_or("free_tier_scope", out.free_tier_scope);
    if (const json::Value* tiers = r.optional("tiers", false)) {
        if (!tiers->is_array()) throw ModelError(r.path("tiers") + ": expected an array");
        for (std::size_t i = 0; i < tiers->size(); ++i)
            out.tiers.push_back(read_tier((*tiers)[i], r.path("tiers") + "[" + std::to_string(i) + "]"));
    }
    out.rules = r.object_or_empty("rules");
    r.finish();
    return out;
}

OperationMapEntry read_operation(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    OperationMapEntry out;
    out.meter_key = r.string("meter_key");
    out.multiplier = r.decimal_or("multiplier", out.multiplier);
    out.rules = r.object_or_empty("rules");
    r.finish();
    return out;
}

StorageRule read_storage_rule(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    StorageRule out;
    out.minimum_storage_duration_days = r.optional_integer("minimum_storage_duration_days");
    out.minimum_billable_object_size_bytes = r.optional_integer("minimum_billable_object_size_bytes");
    out.metadata_overhead_bytes_per_object = r.optional_integer("metadata_overhead_bytes_per_object");
    out.early_delete_penalty_rule = r.optional_object("early_delete_penalty_rule");
    out.retrieval_rule = r.optional_object("retrieval_rule");
    r.finish();
    return out;
}

VersioningCapability read_versioning(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    VersioningCapability out;
    out.supported = r.boolean("supported");
    out.status = ObjectReader::as_enum(r.required("status"), r.path("status"), kVersioningStatuses);
    out.reason = r.optional_string("reason");
    out.noncurrent_storage_billing = r.optional_string("noncurrent_storage_billing");
    out.delete_marker_billing = r.optional_string("delete_marker_billing");
    out.noncurrent_expiration_lifecycle = r.optional_boolean("noncurrent_expiration_lifecycle");
    out.lifecycle_expiration_request_charge = r.optional_boolean("lifecycle_expiration_request_charge");
    out.minimum_storage_duration_days = r.optional_integer("minimum_storage_duration_days");
    out.minimum_billable_object_size_bytes = r.optional_integer("minimum_billable_object_size_bytes");
    out.irreversible_enable = r.optional_boolean("irreversible_enable");
    out.documentation_urls = r.strings_or_empty("documentation_urls");
    out.notes = r.strings_or_empty("notes");
    r.finish();
    return out;
}

LatestAttempt read_latest_attempt(const json::Value& value, const std::string& path) {
    // A dictionary in the reference, written whole by Store.fetch_status: no key is ever null.
    ObjectReader r(value, path);
    LatestAttempt out;
    out.status = ObjectReader::as_enum(r.required("status"), r.path("status"), kAttemptStatuses);
    out.attempted_at = r.string("attempted_at");
    if (const json::Value* since = r.optional("failing_since", false))
        out.failing_since = ObjectReader::as_string(*since, r.path("failing_since"));
    if (const json::Value* error = r.optional("error", false)) out.error = ObjectReader::as_string(*error, r.path("error"));
    r.finish();
    return out;
}

constexpr std::array<std::string_view, 5> kTypedProvenanceKeys{
    "source_mode", "retrieved_at", "source_url", "source_snapshot_sha256", "latest_attempt"};

Provenance read_provenance(const json::Value* value, const std::string& path) {
    Provenance out;
    if (value == nullptr) return out;
    ObjectReader r(*value, path);
    if (const json::Value* mode = r.optional("source_mode", false))
        out.source_mode = ObjectReader::as_enum(*mode, r.path("source_mode"), kSourceModes);
    if (const json::Value* retrieved = r.optional("retrieved_at", false))
        out.retrieved_at = ObjectReader::as_string(*retrieved, r.path("retrieved_at"));
    if (const json::Value* url = r.optional("source_url", false))
        out.source_url = ObjectReader::as_string(*url, r.path("source_url"));
    if (const json::Value* snapshot = r.find("source_snapshot_sha256")) {
        out.source_snapshot_sha256 = snapshot->is_null()
                                         ? std::optional<std::string>{}
                                         : std::optional<std::string>{ObjectReader::as_string(*snapshot, r.path("source_snapshot_sha256"))};
    }
    if (const json::Value* attempt = r.optional("latest_attempt", false))
        out.latest_attempt = read_latest_attempt(*attempt, r.path("latest_attempt"));
    for (auto it = value->begin(); it != value->end(); ++it) {
        bool typed = false;
        for (const auto key : kTypedProvenanceKeys) typed = typed || it.key() == key;
        if (!typed) out.extra[it.key()] = it.value();
    }
    return out;
}

ManifestProfileRef read_profile_ref(const json::Value& value, const std::string& path) {
    ObjectReader r(value, path);
    ManifestProfileRef out;
    out.profile_id = r.string("profile_id");
    out.provider = r.string("provider");
    out.region = r.string("region");
    out.storage_class = r.string("storage_class");
    out.currency = r.string("currency");
    out.href = r.string("href");
    out.sha256 = r.string("sha256");
    out.signature = r.string("signature");
    out.confidence_level = r.string("confidence_level");
    out.effective_at = r.string("effective_at");
    out.expires_at = r.optional_string("expires_at");
    r.finish();
    return out;
}

std::map<std::string, std::string> read_string_map(const json::Value& value, const std::string& path) {
    if (!value.is_object()) throw ModelError(path + ": expected an object");
    std::map<std::string, std::string> out;
    for (auto it = value.begin(); it != value.end(); ++it)
        out.emplace(it.key(), ObjectReader::as_string(it.value(), path + "." + it.key()));
    return out;
}

void read_kind(ObjectReader& r, std::string_view expected) {
    const std::string kind = r.string_or("kind", std::string(expected));
    if (kind != expected) throw ModelError(r.path("kind") + ": expected \"" + std::string(expected) + "\"");
}

// ── writers ─────────────────────────────────────────────────────────────────────────────────────────────────────

template <typename T>
void put(json::Value& object, std::string_view key, const std::optional<T>& value) {
    if (value) object[std::string(key)] = *value;
}

void put(json::Value& object, std::string_view key, const std::optional<Decimal>& value) {
    if (value) object[std::string(key)] = value->to_string();
}

json::Value integrity_json(const Integrity& integrity) {
    return {{"content_sha256", integrity.content_sha256},
            {"signature_alg", integrity.signature_alg},
            {"signature_ref", integrity.signature_ref}};
}

json::Value meter_json(const Meter& meter) {
    json::Value out = json::Value::object();
    out["meter_key"] = meter.meter_key;
    out["meter_type"] = meter.meter_type;
    out["unit"] = meter.unit;
    put(out, "billing_unit", meter.billing_unit);
    out["rounding_rule"] = meter.rounding_rule;
    put(out, "free_tier_amount", meter.free_tier_amount);
    put(out, "free_tier_unit", meter.free_tier_unit);
    out["free_tier_scope"] = meter.free_tier_scope;
    json::Value tiers = json::Value::array();
    for (const auto& tier : meter.tiers) {
        json::Value t = json::Value::object();
        t["tier_start"] = tier.tier_start.to_string();
        put(t, "tier_end", tier.tier_end);
        t["rate"] = tier.rate.to_string();
        t["rate_unit"] = tier.rate_unit;
        tiers.push_back(std::move(t));
    }
    out["tiers"] = std::move(tiers);
    out["rules"] = meter.rules;
    return out;
}

json::Value storage_rule_json(const StorageRule& rule) {
    json::Value out = json::Value::object();
    put(out, "minimum_storage_duration_days", rule.minimum_storage_duration_days);
    put(out, "minimum_billable_object_size_bytes", rule.minimum_billable_object_size_bytes);
    put(out, "metadata_overhead_bytes_per_object", rule.metadata_overhead_bytes_per_object);
    put(out, "early_delete_penalty_rule", rule.early_delete_penalty_rule);
    put(out, "retrieval_rule", rule.retrieval_rule);
    return out;
}

json::Value versioning_json(const VersioningCapability& v) {
    json::Value out = json::Value::object();
    out["supported"] = v.supported;
    out["status"] = kVersioningStatuses.name(v.status);
    put(out, "reason", v.reason);
    put(out, "noncurrent_storage_billing", v.noncurrent_storage_billing);
    put(out, "delete_marker_billing", v.delete_marker_billing);
    put(out, "noncurrent_expiration_lifecycle", v.noncurrent_expiration_lifecycle);
    put(out, "lifecycle_expiration_request_charge", v.lifecycle_expiration_request_charge);
    put(out, "minimum_storage_duration_days", v.minimum_storage_duration_days);
    put(out, "minimum_billable_object_size_bytes", v.minimum_billable_object_size_bytes);
    put(out, "irreversible_enable", v.irreversible_enable);
    out["documentation_urls"] = v.documentation_urls;
    out["notes"] = v.notes;
    return out;
}

json::Value provenance_json(const Provenance& p) {
    json::Value out = p.extra.is_object() ? p.extra : throw std::logic_error("provenance.extra must be a JSON object");
    for (const auto key : kTypedProvenanceKeys)
        if (out.contains(key))
            throw std::logic_error("provenance.extra holds \"" + std::string(key) + "\", which has its own field");
    if (p.source_mode) out["source_mode"] = kSourceModes.name(*p.source_mode);
    put(out, "retrieved_at", p.retrieved_at);
    put(out, "source_url", p.source_url);
    if (p.source_snapshot_sha256) {
        out["source_snapshot_sha256"] = *p.source_snapshot_sha256 ? json::Value(**p.source_snapshot_sha256) : json::Value(nullptr);
    }
    if (p.latest_attempt) {
        json::Value attempt = json::Value::object();
        attempt["status"] = kAttemptStatuses.name(p.latest_attempt->status);
        attempt["attempted_at"] = p.latest_attempt->attempted_at;
        put(attempt, "failing_since", p.latest_attempt->failing_since);
        put(attempt, "error", p.latest_attempt->error);
        out["latest_attempt"] = std::move(attempt);
    }
    return out;
}

}  // namespace models_detail

RatingProfile rating_profile_from_json(const json::Value& value) {
    using models_detail::ObjectReader;
    ObjectReader r(value, "profile");
    RatingProfile out;
    out.schema_version = r.string_or("schema_version", out.schema_version);
    models_detail::read_kind(r, kRatingProfileKind);
    out.profile_id = r.string("profile_id");
    out.catalog_version = r.string("catalog_version");
    out.generated_at = r.string("generated_at");
    out.effective_at = r.string("effective_at");
    out.expires_at = r.optional_string("expires_at");
    out.provider = models_detail::read_provider(r.required("provider"), r.path("provider"));
    out.scope = models_detail::read_scope(r.required("scope"), r.path("scope"));
    out.confidence = models_detail::read_confidence(r.required("confidence"), r.path("confidence"));
    if (const json::Value* operations = r.optional("operation_map", false)) {
        if (!operations->is_object()) throw ModelError(r.path("operation_map") + ": expected an object");
        for (auto it = operations->begin(); it != operations->end(); ++it)
            out.operation_map.emplace(it.key(), models_detail::read_operation(it.value(), r.path("operation_map") + "." + it.key()));
    }
    if (const json::Value* meters = r.optional("meters", false)) {
        if (!meters->is_object()) throw ModelError(r.path("meters") + ": expected an object");
        for (auto it = meters->begin(); it != meters->end(); ++it)
            out.meters.emplace(it.key(), models_detail::read_meter(it.value(), r.path("meters") + "." + it.key()));
    }
    if (const json::Value* rules = r.optional("storage_rules", false)) {
        if (!rules->is_array()) throw ModelError(r.path("storage_rules") + ": expected an array");
        for (std::size_t i = 0; i < rules->size(); ++i)
            out.storage_rules.push_back(
                models_detail::read_storage_rule((*rules)[i], r.path("storage_rules") + "[" + std::to_string(i) + "]"));
    }
    out.known_exclusions = r.strings_or_empty("known_exclusions");
    out.provenance = models_detail::read_provenance(r.optional("provenance", false), r.path("provenance"));
    if (const json::Value* versioning = r.optional("versioning", true))
        out.versioning = models_detail::read_versioning(*versioning, r.path("versioning"));
    out.integrity = models_detail::read_integrity(r.optional("integrity", false), r.path("integrity"));
    r.finish();
    return out;
}

json::Value to_json(const RatingProfile& profile) {
    using models_detail::put;
    json::Value out = json::Value::object();
    out["schema_version"] = profile.schema_version;
    out["kind"] = kRatingProfileKind;
    out["profile_id"] = profile.profile_id;
    out["catalog_version"] = profile.catalog_version;
    out["generated_at"] = profile.generated_at;
    out["effective_at"] = profile.effective_at;
    put(out, "expires_at", profile.expires_at);
    out["provider"] = {{"id", profile.provider.id},
                       {"display_name", profile.provider.display_name},
                       {"api_family", profile.provider.api_family}};
    out["scope"] = {{"region", profile.scope.region},
                    {"storage_class", profile.scope.storage_class},
                    {"currency", profile.scope.currency}};
    out["confidence"] = {{"level", profile.confidence.level},
                         {"score", profile.confidence.score.to_string()},
                         {"reasons", profile.confidence.reasons},
                         {"unknowns", profile.confidence.unknowns}};
    json::Value operations = json::Value::object();
    for (const auto& [key, entry] : profile.operation_map)
        operations[key] = {{"meter_key", entry.meter_key}, {"multiplier", entry.multiplier.to_string()}, {"rules", entry.rules}};
    out["operation_map"] = std::move(operations);
    json::Value meters = json::Value::object();
    for (const auto& [key, meter] : profile.meters) meters[key] = models_detail::meter_json(meter);
    out["meters"] = std::move(meters);
    json::Value rules = json::Value::array();
    for (const auto& rule : profile.storage_rules) rules.push_back(models_detail::storage_rule_json(rule));
    out["storage_rules"] = std::move(rules);
    out["known_exclusions"] = profile.known_exclusions;
    out["provenance"] = models_detail::provenance_json(profile.provenance);
    if (profile.versioning) out["versioning"] = models_detail::versioning_json(*profile.versioning);
    out["integrity"] = models_detail::integrity_json(profile.integrity);
    return out;
}

Manifest manifest_from_json(const json::Value& value) {
    using models_detail::ObjectReader;
    ObjectReader r(value, "manifest");
    Manifest out;
    out.schema_version = r.string_or("schema_version", out.schema_version);
    models_detail::read_kind(r, kManifestKind);
    out.catalog_version = r.string("catalog_version");
    out.generated_at = r.string("generated_at");
    out.profile_count = r.integer("profile_count");
    const json::Value& profiles = r.required("profiles");
    if (!profiles.is_array()) throw ModelError(r.path("profiles") + ": expected an array");
    for (std::size_t i = 0; i < profiles.size(); ++i)
        out.profiles.push_back(models_detail::read_profile_ref(profiles[i], r.path("profiles") + "[" + std::to_string(i) + "]"));
    out.full_catalog = models_detail::read_string_map(r.required("full_catalog"), r.path("full_catalog"));
    out.schemas = models_detail::read_string_map(r.required("schemas"), r.path("schemas"));
    out.integrity = models_detail::read_integrity(r.optional("integrity", false), r.path("integrity"));
    r.finish();
    return out;
}

json::Value to_json(const Manifest& manifest) {
    using models_detail::put;
    json::Value out = json::Value::object();
    out["schema_version"] = manifest.schema_version;
    out["kind"] = kManifestKind;
    out["catalog_version"] = manifest.catalog_version;
    out["generated_at"] = manifest.generated_at;
    out["profile_count"] = manifest.profile_count;
    json::Value profiles = json::Value::array();
    for (const auto& ref : manifest.profiles) {
        json::Value entry = {{"profile_id", ref.profile_id},
                             {"provider", ref.provider},
                             {"region", ref.region},
                             {"storage_class", ref.storage_class},
                             {"currency", ref.currency},
                             {"href", ref.href},
                             {"sha256", ref.sha256},
                             {"signature", ref.signature},
                             {"confidence_level", ref.confidence_level},
                             {"effective_at", ref.effective_at}};
        put(entry, "expires_at", ref.expires_at);
        profiles.push_back(std::move(entry));
    }
    out["profiles"] = std::move(profiles);
    out["full_catalog"] = manifest.full_catalog;
    out["schemas"] = manifest.schemas;
    out["integrity"] = models_detail::integrity_json(manifest.integrity);
    return out;
}

RatingProfile parse_rating_profile(std::string_view bytes) { return rating_profile_from_json(json::parse(bytes)); }

std::string rating_profile_bytes(const RatingProfile& profile) { return json::artifact_bytes(to_json(profile)); }

Manifest parse_manifest(std::string_view bytes) { return manifest_from_json(json::parse(bytes)); }

std::string manifest_bytes(const Manifest& manifest) { return json::artifact_bytes(to_json(manifest)); }

std::string rating_profile_hash_bytes(const RatingProfile& profile) {
    RatingProfile blank = profile;
    blank.integrity.content_sha256.clear();
    blank.integrity.signature_ref.clear();
    return rating_profile_bytes(blank);
}

std::string_view to_string(SourceMode mode) { return models_detail::kSourceModes.name(mode); }
std::string_view to_string(AttemptStatus status) { return models_detail::kAttemptStatuses.name(status); }
std::string_view to_string(VersioningStatus status) { return models_detail::kVersioningStatuses.name(status); }

}  // namespace vh::pricebot
