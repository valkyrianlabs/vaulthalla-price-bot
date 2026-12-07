// Copyright (c) 2026 Valkyrian Labs LLC
#include "goldens.hpp"
#include "pricebot/json.hpp"
#include "pricebot/models.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>

namespace vh::pricebot {
namespace {

RatingProfile golden_profile(const std::string& relative) {
    return parse_rating_profile(test::read_golden("artifacts/profiles/" + relative));
}

json::Value golden_profile_json(const std::string& relative) {
    return json::parse(test::read_golden("artifacts/profiles/" + relative));
}

// Expects a ModelError whose message names `field`.
void expect_model_error(const json::Value& document, const std::string& field) {
    try {
        static_cast<void>(rating_profile_from_json(document));
        ADD_FAILURE() << "accepted a document with a bad " << field;
    } catch (const ModelError& error) {
        EXPECT_NE(std::string(error.what()).find(field), std::string::npos) << error.what();
    }
}

TEST(Models, AFailingProviderKeepsItsLastRatesMarkedFailed) {
    const RatingProfile r2 = golden_profile("cloudflare-r2/global/standard.json");
    const Provenance& p = r2.provenance;
    ASSERT_TRUE(p.source_mode.has_value());
    EXPECT_EQ(*p.source_mode, SourceMode::live);
    EXPECT_EQ(p.retrieved_at, "2026-12-07T12:00:00Z");
    EXPECT_EQ(p.source_url, "https://developers.cloudflare.com/r2/platform/pricing/");
    EXPECT_EQ(r2.effective_at, *p.retrieved_at);
    EXPECT_EQ(r2.catalog_version, "20261207T120000Z");
    EXPECT_EQ(r2.expires_at, "2026-12-12T12:30:00Z");

    ASSERT_TRUE(p.latest_attempt.has_value());
    EXPECT_EQ(p.latest_attempt->status, AttemptStatus::failed);
    EXPECT_EQ(p.latest_attempt->attempted_at, "2026-12-09T12:00:00Z");
    EXPECT_EQ(p.latest_attempt->failing_since, "2026-12-08T12:00:00Z");
    ASSERT_TRUE(p.latest_attempt->error.has_value());
    EXPECT_EQ(p.latest_attempt->error->rfind("ValueError: Parser sentinel phrase(s) missing", 0), 0u);

    ASSERT_FALSE(r2.confidence.unknowns.empty());
    EXPECT_EQ(r2.confidence.unknowns[0].rfind("Cloudflare R2 price source has failed to refresh since 2026-12-08T12:00:00Z", 0), 0u);
    EXPECT_NE(r2.confidence.unknowns[0].find("2026-12-07T12:00:00Z"), std::string::npos);
    EXPECT_EQ(r2.meters.at("storage").tiers.at(0).rate.to_string(), "0.015");
}

TEST(Models, AWorkingProviderReportsItsLatestAttemptSucceeded) {
    const RatingProfile b2 = golden_profile("backblaze-b2/global/standard.json");
    ASSERT_TRUE(b2.provenance.latest_attempt.has_value());
    EXPECT_EQ(b2.provenance.latest_attempt->status, AttemptStatus::succeeded);
    EXPECT_EQ(b2.provenance.latest_attempt->attempted_at, "2026-12-09T12:00:00Z");
    EXPECT_FALSE(b2.provenance.latest_attempt->failing_since.has_value());
    EXPECT_FALSE(b2.provenance.latest_attempt->error.has_value());
    ASSERT_TRUE(b2.provenance.source_snapshot_sha256.has_value());
    ASSERT_TRUE(b2.provenance.source_snapshot_sha256->has_value());
    EXPECT_EQ(b2.provenance.source_snapshot_sha256->value().size(), 64u);
    EXPECT_EQ(b2.provenance.extra.at("source"), "Backblaze B2 pricing page");

    const Meter& storage = b2.meters.at("storage");
    EXPECT_EQ(storage.billing_unit, "gb_month");
    EXPECT_EQ(storage.free_tier_amount->to_string(), "10");
    EXPECT_EQ(storage.tiers.at(0).rate.to_string(), "0.00695");
    EXPECT_FALSE(storage.tiers.at(0).tier_end.has_value());
    EXPECT_EQ(b2.meters.at("egress").rules.at("included_egress_multiple_of_storage"), "3");
}

TEST(Models, AManualProfileHasNoFetchProvenance) {
    const RatingProfile minio = golden_profile("minio/operator/manual.json");
    EXPECT_EQ(minio.provenance.source_mode, SourceMode::manual);
    EXPECT_FALSE(minio.provenance.retrieved_at.has_value());
    EXPECT_FALSE(minio.provenance.source_url.has_value());
    EXPECT_FALSE(minio.provenance.latest_attempt.has_value());
    // Present, and null.
    ASSERT_TRUE(minio.provenance.source_snapshot_sha256.has_value());
    EXPECT_FALSE(minio.provenance.source_snapshot_sha256->has_value());
    EXPECT_EQ(minio.provenance.extra.at("manual_required"), true);
    EXPECT_TRUE(minio.meters.empty());
    ASSERT_TRUE(minio.versioning.has_value());
    EXPECT_EQ(minio.versioning->status, VersioningStatus::unverified);
    EXPECT_FALSE(minio.versioning->supported);
}

TEST(Models, AwsCarriesTiersStorageRulesAndVersioning) {
    const RatingProfile standard = golden_profile("aws-s3/us-east-1/standard.json");
    const auto& tiers = standard.meters.at("storage").tiers;
    ASSERT_GT(tiers.size(), 1u);
    ASSERT_TRUE(tiers[0].tier_end.has_value());
    EXPECT_TRUE(*tiers[0].tier_end == tiers[1].tier_start);

    const RatingProfile ia = golden_profile("aws-s3/us-east-1/standard-ia.json");
    ASSERT_EQ(ia.storage_rules.size(), 1u);
    EXPECT_EQ(ia.storage_rules[0].minimum_storage_duration_days, 30);
    EXPECT_EQ(ia.storage_rules[0].minimum_billable_object_size_bytes, 131072);
    EXPECT_FALSE(ia.storage_rules[0].metadata_overhead_bytes_per_object.has_value());
    ASSERT_TRUE(ia.versioning.has_value());
    EXPECT_EQ(ia.versioning->status, VersioningStatus::supported);
    EXPECT_EQ(ia.versioning->minimum_storage_duration_days, 30);
    EXPECT_EQ(ia.operation_map.at("GetObjectVersion").meter_key, "request_read");
}

TEST(Models, TheManifestListsEveryPublishedProfile) {
    const Manifest manifest = parse_manifest(test::read_golden("artifacts/manifest.json"));
    EXPECT_EQ(manifest.profile_count, 22);
    ASSERT_EQ(manifest.profiles.size(), 22u);
    EXPECT_EQ(manifest.generated_at, "2026-12-09T12:30:00Z");
    for (const auto& ref : manifest.profiles) {
        EXPECT_EQ(ref.expires_at, "2026-12-12T12:30:00Z") << ref.profile_id;
        EXPECT_EQ(ref.signature, ref.href + ".sig");
    }
    EXPECT_EQ(manifest.full_catalog.at("href"), "catalog/full.json.zst");
    EXPECT_EQ(manifest.integrity.signature_ref, "manifest.json.sig");
}

TEST(Models, WritesDefaultsAndOmitsEmptyOptionals) {
    // exclude_none: an empty optional is left out; a field with a default is always written.
    RatingProfile profile;
    profile.profile_id = "example/global/standard";
    profile.catalog_version = "20261209T120000Z";
    profile.generated_at = profile.effective_at = "2026-12-09T12:00:00Z";
    profile.provider = {.id = "example", .display_name = "Example", .api_family = "s3-compatible"};
    profile.scope = {.region = "global", .storage_class = "standard", .currency = "USD"};
    profile.confidence.level = "high";
    profile.confidence.score = Decimal::parse("0.90");
    Meter storage;
    storage.meter_key = "storage";
    storage.meter_type = "storage_byte_hours";
    storage.unit = "byte_hour";
    storage.tiers.push_back({.tier_start = Decimal(), .tier_end = std::nullopt, .rate = Decimal::parse("0.0060"), .rate_unit = "gb_month"});
    profile.meters.emplace("storage", storage);
    profile.provenance.source_mode = SourceMode::live;
    profile.provenance.source_snapshot_sha256 = std::optional<std::string>{};

    const json::Value out = to_json(profile);
    EXPECT_FALSE(out.contains("expires_at"));
    EXPECT_FALSE(out.contains("versioning"));
    EXPECT_EQ(out.at("kind"), "vaulthalla.rating_profile");
    EXPECT_EQ(out.at("schema_version"), "1.0");
    EXPECT_EQ(out.at("integrity").at("signature_alg"), "Ed25519");
    const json::Value& meter = out.at("meters").at("storage");
    EXPECT_FALSE(meter.contains("billing_unit"));
    EXPECT_FALSE(meter.contains("free_tier_amount"));
    EXPECT_EQ(meter.at("rounding_rule"), "none");
    EXPECT_EQ(meter.at("free_tier_scope"), "none");
    EXPECT_EQ(meter.at("rules"), json::Value::object());
    EXPECT_EQ(meter.at("tiers").at(0).at("rate"), "0.0060");
    EXPECT_FALSE(meter.at("tiers").at(0).contains("tier_end"));
    EXPECT_TRUE(out.at("provenance").at("source_snapshot_sha256").is_null());
    EXPECT_FALSE(out.at("provenance").contains("retrieved_at"));

    // And back again, unchanged.
    EXPECT_EQ(rating_profile_bytes(rating_profile_from_json(out)), json::artifact_bytes(out));
}

TEST(Models, ExtraProvenanceCannotShadowATypedKey) {
    RatingProfile profile = golden_profile("minio/operator/manual.json");
    profile.provenance.extra["retrieved_at"] = "2026-12-09T12:00:00Z";
    EXPECT_THROW(static_cast<void>(to_json(profile)), std::logic_error);
}

TEST(Models, RefusesUnknownMissingAndMistypedFields) {
    const std::string file = "backblaze-b2/global/standard.json";
    {
        json::Value doc = golden_profile_json(file);
        doc["surprise"] = 1;
        expect_model_error(doc, "profile.surprise");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["meters"]["storage"]["tiers"][0]["discount"] = "0.1";
        expect_model_error(doc, "profile.meters.storage.tiers[0].discount");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["meters"]["storage"]["tiers"][0].erase("rate");
        expect_model_error(doc, "profile.meters.storage.tiers[0].rate");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["meters"]["storage"]["tiers"][0]["rate"] = "0.00695 USD";
        expect_model_error(doc, "profile.meters.storage.tiers[0].rate");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["meters"]["storage"]["rounding_rule"] = nullptr;
        expect_model_error(doc, "profile.meters.storage.rounding_rule");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["kind"] = "vaulthalla.price_manifest";
        expect_model_error(doc, "profile.kind");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["provenance"]["latest_attempt"]["status"] = "running";
        expect_model_error(doc, "profile.provenance.latest_attempt.status");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["provenance"]["latest_attempt"]["retries"] = 3;
        expect_model_error(doc, "profile.provenance.latest_attempt.retries");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["provenance"]["source_mode"] = "guess";
        expect_model_error(doc, "profile.provenance.source_mode");
    }
    {
        json::Value doc = golden_profile_json(file);
        doc["versioning"]["supported"] = "yes";
        expect_model_error(doc, "profile.versioning.supported");
    }
    {
        json::Value doc = golden_profile_json("aws-s3/us-east-1/standard-ia.json");
        doc["storage_rules"][0]["minimum_storage_duration_days"] = "30";
        expect_model_error(doc, "profile.storage_rules[0].minimum_storage_duration_days");
    }
}

TEST(Models, ReadsOptionalNullsAndAbsentDefaultsLikeTheReference) {
    json::Value doc = golden_profile_json("backblaze-b2/global/standard.json");
    doc["expires_at"] = nullptr;                          // Optional: null reads as absent
    doc["meters"]["storage"].erase("rounding_rule");      // has a default
    doc["meters"]["storage"]["tiers"][0].erase("tier_start");
    const RatingProfile profile = rating_profile_from_json(doc);
    EXPECT_FALSE(profile.expires_at.has_value());
    EXPECT_EQ(profile.meters.at("storage").rounding_rule, "none");
    EXPECT_TRUE(profile.meters.at("storage").tiers.at(0).tier_start.is_zero());
}

}  // namespace
}  // namespace vh::pricebot
