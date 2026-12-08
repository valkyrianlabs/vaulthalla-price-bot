// Copyright (c) 2026 Valkyrian Labs LLC
//
// Cloudflare R2: price_bot/providers/cloudflare_r2.py. The docs page is served as Markdown: one table, a column per
// storage class.
#include "common.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/scrape.hpp"
#include "pricebot/parse/text.hpp"

#include <algorithm>
#include <optional>

namespace vh::pricebot::parse {

namespace {

using providers::dec;

constexpr std::string_view kS3ApiDocUrl = "https://developers.cloudflare.com/r2/api/s3/api/";

using PricingTable = std::map<std::string, std::vector<std::string>>;

VersioningCapability r2_versioning() {
    return build::unsupported_versioning(
        "Cloudflare R2 does not implement S3 object versioning (PutBucketVersioning/ListObjectVersions)",
        {std::string(kS3ApiDocUrl)},
        {
            "The R2 S3 API compatibility page lists GetBucketVersioning and PutBucketVersioning as unimplemented and "
            "does not list ListObjectVersions or a versionId parameter on GetObject.",
            "Overwrites and deletes on R2 replace or remove the only copy; there are no noncurrent versions or delete "
            "markers to bill.",
        });
}

// _pricing_table(): rows of the Markdown table whose header names both storage classes, keyed by lowercased row label
// (footnote markup dropped); nullopt when the page has no such table.
std::optional<PricingTable> pricing_table(std::string_view text) {
    static const Regex footnote(R"(<sup>.*?</sup>)");
    static const Regex parenthesis(R"(\s*\(.*?\))");
    const std::vector<std::string_view> lines = text::split_lines(text);
    for (std::size_t index = 0; index < lines.size(); ++index) {
        const std::vector<std::string> header = markdown_cells(lines[index]);
        if (header.size() < 3) continue;
        if (text::lower(header[1]).find("standard storage") == std::string::npos) continue;
        if (text::lower(header[2]).find("infrequent access storage") == std::string::npos) continue;
        PricingTable rows;
        for (std::size_t r = index + 2; r < lines.size(); ++r) {
            const std::string_view row = text::strip(lines[r]);
            if (row.empty() || row.front() != '|') break;
            std::vector<std::string> cells;
            for (const std::string_view cell : text::split(text::strip_char(row, '|'), '|'))
                cells.emplace_back(text::strip(footnote.replace_all(cell, "")));
            std::string label = text::lower(text::strip(parenthesis.replace_all(cells.front(), "")));
            rows[std::move(label)] = std::vector<std::string>(cells.begin() + 1, cells.end());  // a later row replaces
        }
        return rows;
    }
    return std::nullopt;
}

Decimal cell_price(const PricingTable& table, const std::string& label, std::size_t column, const std::string& what) {
    static const Regex dollar(R"(\$\s*([0-9.,]+))");
    const auto row = table.find(label);
    if (row == table.end() || row->second.size() <= column)
        throw ParseError::value_error("Could not find " + what + " in the R2 pricing table");
    return captured_decimal(dollar, row->second[column], "Could not parse decimal for " + what);
}

bool egress_free(const PricingTable& table) {
    const auto row = table.find("egress");
    if (row == table.end() || row->second.empty()) return false;
    return std::all_of(row->second.begin(), row->second.end(),
                       [](const std::string& cell) { return text::lower(cell).starts_with("free"); });
}

RatingProfile r2_profile(const std::string& storage_class, const ParseInputs& inputs, const Decimal& storage,
                         const Decimal& class_a, const Decimal& class_b, const std::optional<Decimal>& retrieval,
                         bool free_tier, std::optional<std::int64_t> min_days) {
    build::BaseProfile spec;
    spec.provider_id = "cloudflare-r2";
    spec.display_name = "Cloudflare R2";
    spec.region = "global";
    spec.storage_class = storage_class;
    spec.confidence_level = "high";
    spec.confidence_score = "0.92";
    spec.confidence_reasons = {"official docs markdown/html parser sentinels passed"};
    spec.provenance = {{"source", "Cloudflare R2 pricing docs"}};
    spec.versioning = r2_versioning();
    RatingProfile profile = build::base_profile(spec, inputs.generated_at, inputs.catalog_version, inputs.source_snapshot_sha256);

    const auto with_free_tier = [&](build::MeterSpec meter, std::string_view amount, std::string unit) {
        meter.rounding_rule = "ceil_to_billing_unit";
        if (free_tier) {
            meter.free_tier_amount = dec(amount);
            meter.free_tier_unit = std::move(unit);
            meter.free_tier_scope = "account_month";
        }
        return build::meter(meter);
    };
    profile.meters = {
        {"storage", with_free_tier(providers::billed("storage", "storage_byte_hours", "byte_hour", storage, "gb_month"), "10",
                                   "gb_month")},
        {"request_class_a", with_free_tier(providers::billed("request_class_a", "request", "operation", class_a,
                                                             "million_operations"),
                                           "1", "million_operations")},
        {"request_class_b", with_free_tier(providers::billed("request_class_b", "request", "operation", class_b,
                                                             "million_operations"),
                                           "10", "million_operations")},
        {"free_operations", providers::free_operations_meter()},
        {"egress", build::meter(providers::billed("egress", "egress_bytes", "byte", dec("0"), "gb"))},
    };
    if (retrieval) {
        profile.meters["retrieval"] =
            build::meter(providers::billed("retrieval", "retrieval_bytes", "byte", *retrieval, "gb"));
    }
    profile.operation_map = {
        {"ListObjectsV2", build::op_map("request_class_a")},
        {"HeadObject", build::op_map("request_class_b")},
        {"GetObject", build::op_map("request_class_b")},
        {"PutObject", build::op_map("request_class_a")},
        {"CopyObject", build::op_map("request_class_a")},
        {"CreateMultipartUpload", build::op_map("request_class_a")},
        {"UploadPart", build::op_map("request_class_a")},
        {"UploadPartCopy", build::op_map("request_class_a")},
        {"CompleteMultipartUpload", build::op_map("request_class_a")},
        {"AbortMultipartUpload", build::op_map("free_operations")},
        {"DeleteObject", build::op_map("free_operations")},
        {"LifecycleTransition", build::op_map("request_class_a")},
        {"RestoreObject", build::op_map("request_class_b")},
    };
    if (min_days) {
        build::StorageRuleSpec rule;
        rule.min_days = *min_days;
        profile.storage_rules = {build::storage_rule(rule)};
    }
    return profile;
}

}  // namespace

std::vector<RatingProfile> cloudflare_r2_profiles(std::string_view payload, const ParseInputs& inputs) {
    const std::string text = text::decode_utf8_replace(payload);
    require_phrases(text, {"R2", "Class A", "Class B", "Infrequent Access"});
    const std::optional<PricingTable> table = pricing_table(text);
    if (!table) throw ParseError::value_error("R2 pricing page has no Standard / Infrequent Access pricing table");
    if (!egress_free(*table)) throw ParseError::value_error("R2 pricing table no longer lists egress as free");
    const Decimal standard_storage = cell_price(*table, "storage", 0, "R2 Standard storage");
    const Decimal standard_a = cell_price(*table, "class a operations", 0, "R2 Standard Class A");
    const Decimal standard_b = cell_price(*table, "class b operations", 0, "R2 Standard Class B");
    const Decimal ia_storage = cell_price(*table, "storage", 1, "R2 IA storage");
    const Decimal ia_a = cell_price(*table, "class a operations", 1, "R2 IA Class A");
    const Decimal ia_b = cell_price(*table, "class b operations", 1, "R2 IA Class B");
    const Decimal ia_retrieval = cell_price(*table, "data retrieval", 1, "R2 IA retrieval");
    return {
        r2_profile("standard", inputs, standard_storage, standard_a, standard_b, std::nullopt, true, std::nullopt),
        r2_profile("infrequent-access", inputs, ia_storage, ia_a, ia_b, ia_retrieval, false, 30),
    };
}

}  // namespace vh::pricebot::parse
