// Copyright (c) 2026 Valkyrian Labs LLC
//
// Backblaze B2: price_bot/providers/backblaze_b2.py.
#include "common.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/scrape.hpp"

namespace vh::pricebot::parse {

namespace {

using providers::dec;

constexpr std::string_view kPricingPageUrl = "https://www.backblaze.com/cloud-storage/pricing";
constexpr std::string_view kTransactionPricingUrl = "https://www.backblaze.com/cloud-storage/transaction-pricing";
constexpr std::string_view kFileVersionsDocUrl = "https://www.backblaze.com/docs/cloud-storage-file-versions";
constexpr std::string_view kLifecycleDocUrl = "https://www.backblaze.com/docs/cloud-storage-lifecycle-rules";

// Matched against the page text with whitespace collapsed; the first pattern that matches wins. A plan card is
// matched from its own heading: no other "Backblaze B2" heading and no other price between it and "Starts at".
#define B2_CARD R"((?:(?!Backblaze B2\b|\$).){0,400}?Starts at\s*\$\s*([0-9.]+)\s*/\s*TB)"
const std::vector<std::string_view> kStoragePatterns{
    R"(at a rate of \$\s*([0-9.]+)\s*/\s*TB)",
    R"(Backblaze B2\s+(?!Overdrive))" B2_CARD,
};
const std::vector<std::string_view> kClassDPatterns{R"(Class D.{0,80}?\$\s*([0-9.]+)\s+per\s+10,000)"};
const std::vector<std::string_view> kEgressOveragePatterns{
    R"(overage is billed at \$\s*([0-9.]+)\s*(?:/|per)\s*GB)",
    R"((?:beyond|above)\s+[0-9]+\s*[x×].{0,40}?\$\s*([0-9.]+)\s*/\s*GB)",
    R"(then \$\s*([0-9.]+)\s*/\s*GB)",
};
const std::vector<std::string_view> kFreeEgressMultiplePatterns{
    R"(free\s+(?:egress\s+)?up to\s+([0-9]+)\s*[x×])",
    R"(Free\s+([0-9]+)\s*[x×]\s+monthly egress)",
};
const std::vector<std::string_view> kOverdrivePatterns{
    R"(Overdrive[^$]{0,300}?pricing starts at \$\s*([0-9.]+)\s*per\s*TB)",
    R"(Backblaze B2 Overdrive\b)" B2_CARD,
};
#undef B2_CARD

// Every S3 call Vaulthalla makes is Class A, B or C, free for pay-as-you-go accounts. Class D is outbound event
// notifications only, which Vaulthalla never sends, so no operation maps to the class_d meter.
const std::vector<std::string> kFreeOperations{
    "ListObjectsV2",       "HeadObject",          "GetObject",         "PutObject",           "CopyObject",
    "CreateMultipartUpload", "UploadPart",        "UploadPartCopy",    "CompleteMultipartUpload",
    "AbortMultipartUpload", "DeleteObject",       "LifecycleTransition", "RestoreObject",     "ListObjectVersions",
    "GetObjectVersion",    "HeadObjectVersion",   "CopyObjectVersion", "DeleteObjectVersion", "GetBucketVersioning",
    "PutBucketVersioning",
};

VersioningCapability b2_versioning() {
    VersioningCapability v;
    v.supported = true;
    v.status = VersioningStatus::supported;
    v.noncurrent_storage_billing = "storage_class_rate";
    v.noncurrent_expiration_lifecycle = true;
    v.lifecycle_expiration_request_charge = false;
    v.minimum_storage_duration_days = 0;
    v.minimum_billable_object_size_bytes = 0;
    v.irreversible_enable = true;
    v.documentation_urls = {std::string(kFileVersionsDocUrl), std::string(kLifecycleDocUrl), std::string(kPricingPageUrl),
                            std::string(kTransactionPricingUrl)};
    v.notes = {
        "Every B2 bucket keeps all file versions; versioning cannot be turned off.",
        "Old (hidden) versions are stored data and bill at the bucket's storage rate per byte-hour; there is no minimum "
        "file size or storage duration.",
        "Lifecycle rules (daysFromHidingToDeleting) delete old versions after a number of days; lifecycle deletion is not "
        "billed as a transaction.",
        "Hide markers (B2's delete markers) carry no file content; the pricing page does not describe billing them "
        "separately.",
    };
    return v;
}

RatingProfile b2_profile(const std::string& storage_class, const ParseInputs& inputs, const Decimal& storage_gb_rate,
                         const Decimal& class_d_rate, const Decimal& egress_rate, const Decimal& free_egress_multiple,
                         bool overdrive) {
    build::BaseProfile spec;
    spec.provider_id = "backblaze-b2";
    spec.display_name = "Backblaze B2";
    spec.region = "global";
    spec.storage_class = storage_class;
    spec.confidence_level = "medium-high";
    spec.confidence_score = "0.80";
    spec.confidence_reasons = {"official pricing page parser sentinels passed"};
    spec.provenance = {{"source", "Backblaze B2 pricing page"}, {"no_minimum_file_size_or_duration", true}};
    spec.versioning = b2_versioning();
    RatingProfile profile = build::base_profile(spec, inputs.generated_at, inputs.catalog_version, inputs.source_snapshot_sha256);

    build::MeterSpec storage = providers::billed("storage", "storage_byte_hours", "byte_hour", storage_gb_rate, "gb_month");
    if (!overdrive) {
        storage.free_tier_amount = dec("10");
        storage.free_tier_unit = "gb_month";
        storage.free_tier_scope = "account_month";
    }
    build::MeterSpec egress = providers::billed("egress", "egress_bytes", "byte", egress_rate, "gb");
    if (!overdrive) egress.rules = {{"included_egress_multiple_of_storage", free_egress_multiple.to_string()}};
    build::MeterSpec class_d = providers::billed("class_d", "request", "operation", class_d_rate, "request_10000");
    class_d.free_tier_amount = dec("2500");
    class_d.free_tier_unit = "operation";
    class_d.free_tier_scope = "account_day";

    profile.meters = {
        {"storage", build::meter(storage)},
        {"egress", build::meter(egress)},
        {"free_operations", providers::free_operations_meter()},
        {"class_d", build::meter(class_d)},
    };
    profile.operation_map = providers::all_to(kFreeOperations, "free_operations");
    return profile;
}

}  // namespace

std::vector<RatingProfile> backblaze_b2_profiles(std::string_view payload, const ParseInputs& inputs) {
    const std::string text = flat_text(payload);
    require_phrases(text, {"Backblaze B2", "first 10GB", "Class D", "2,500", "Overdrive"});
    const Decimal storage_tb = first_decimal(kStoragePatterns, text, "B2 storage");
    const Decimal class_d = first_decimal(kClassDPatterns, text, "B2 Class D");
    const Decimal egress = first_decimal(kEgressOveragePatterns, text, "B2 egress overage");
    const Decimal free_egress_multiple = first_decimal(kFreeEgressMultiplePatterns, text, "B2 free egress multiple");
    const Decimal overdrive_tb = first_decimal(kOverdrivePatterns, text, "B2 Overdrive");
    const Decimal thousand = dec("1000");
    return {
        b2_profile("standard", inputs, storage_tb.divided_by(thousand), class_d, egress, free_egress_multiple, false),
        b2_profile("overdrive", inputs, overdrive_tb.divided_by(thousand), class_d, dec("0"), free_egress_multiple, true),
    };
}

}  // namespace vh::pricebot::parse
