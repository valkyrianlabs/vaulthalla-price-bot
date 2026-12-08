// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/models.hpp"
#include "pricebot/parser.hpp"

#include <cstddef>
#include <string_view>
#include <vector>

// The parsers, one per provider the reference has (price_bot/providers/*.py). Each takes the fetched source bytes and
// returns the profiles the reference's build_profiles returns for them, or throws ParseError where the reference raises.
namespace vh::pricebot::parse {

// Pricing pages (HTML or Markdown).
[[nodiscard]] std::vector<RatingProfile> backblaze_b2_profiles(std::string_view payload, const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> cloudflare_r2_profiles(std::string_view payload, const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> wasabi_profiles(std::string_view payload, const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> digitalocean_spaces_profiles(std::string_view payload, const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> storj_profiles(std::string_view payload, const ParseInputs& inputs);

// AWS S3: the payload is the stored snapshot, a "vaulthalla.aws-s3-offer-extract.v1" bundle of per-region AWS Price
// List offers (AmazonS3 + AWSDataTransfer; price_bot/providers/aws_offer.py, parse_payload). One profile per region
// and storage class (standard, standard-ia), regions in key order. Prices are read from the offers' decimal strings
// straight into Decimal: the JSON reader refuses every non-integer number, so no price passes through a double.
[[nodiscard]] std::vector<RatingProfile> aws_s3_profiles(std::string_view payload, const ParseInputs& inputs);

// The manual providers (MinIO, Ceph, Other): no price list exists, so nothing is fetched or parsed. One rate-less
// profile each, as the reference's manual_profiles(catalog_version) makes it (provenance source_mode "manual",
// source_snapshot_sha256 null); inputs.source_snapshot_sha256 is ignored.
[[nodiscard]] std::vector<RatingProfile> minio_profiles(const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> ceph_profiles(const ParseInputs& inputs);
[[nodiscard]] std::vector<RatingProfile> other_profiles(const ParseInputs& inputs);

// One provider the bot knows, as the reference's all_fetchers() lists it.
struct ProviderEntry {
    std::string_view key;           // "aws-s3", "backblaze-b2", ...
    std::string_view display_name;  // "AWS S3", ...
    bool requires_fetch;            // false for the manual providers
    std::size_t max_payload_bytes;  // what parse() accepts for it (0 for the manual providers: no payload)
};

// The Parser that runs every provider's parser in this process. Provider keys are the reference's.
//
// Input bounds, checked before any parsing (the reference has none):
//   - pricing pages: kMaxPageBytes (16 MiB; no pricing page comes near it);
//   - AWS: kMaxAwsSnapshotBytes (2 MiB). The snapshot holds only the trimmed offers, about 9 KB of compact JSON per
//     region (45 KB for the five default regions), so the bound leaves room for every AWS region many times over while
//     refusing an untrimmed offer file (a regional AWSDataTransfer offer alone is ~1.5 MB, the global AmazonS3 file
//     hundreds of MB). It also caps the JSON tree the parser builds (JSON nesting is capped at 64 levels).
//   - manual providers: an empty payload gives their manual profiles; any payload is refused with the reference's
//     "RuntimeError: <key> has no price list to parse".
class InProcessParser final : public Parser {
public:
    static constexpr std::size_t kMaxPageBytes = 16u * 1024 * 1024;
    static constexpr std::size_t kMaxAwsSnapshotBytes = 2u * 1024 * 1024;

    [[nodiscard]] std::vector<RatingProfile> parse(std::string_view provider_key, std::string_view payload,
                                                   const ParseInputs& inputs) const override;

    // Every provider, in the reference's order (price_bot/providers/__init__.py, all_fetchers).
    [[nodiscard]] static const std::vector<ProviderEntry>& providers();

    // The keys of providers(), in the same order.
    [[nodiscard]] static const std::vector<std::string_view>& provider_keys();
};

}  // namespace vh::pricebot::parse
