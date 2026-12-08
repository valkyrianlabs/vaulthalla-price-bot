// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/clock.hpp"
#include "pricebot/json.hpp"
#include "pricebot/transport.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <istream>
#include <string>
#include <string_view>

// The AWS fetch path (price_bot/providers/aws_offer.py: trim_offer, build_extract_bundle, download_offer_json): each
// region's AmazonS3 and AWSDataTransfer offer files are downloaded and cut down to the SKUs Vaulthalla prices, still
// in AWS shape, and the cut-down offers of every region make the stored snapshot (the bundle the AWS parser reads).
//
// A raw offer file may be up to 64 MiB (sources::kMaxAwsOfferBytes). It is never held in memory: the download streams
// into a temporary file, and trimming reads that file through nlohmann's SAX interface, building a JSON tree only for
// the four metadata fields, for one product at a time (to test it against the selectors), and for the terms of the
// products kept. Bounds on what is built:
//   - a product, a kept SKU's terms or a metadata field larger than kMaxCapturedValues JSON values is refused (a real
//     product has about 20 attributes; a term a handful of price dimensions);
//   - more than kMaxKeptSkus kept SKUs in one offer is refused (the selectors want exactly one SKU each, eight per
//     region in all, so anything near the bound fails validation anyway).
// So memory stays near kMaxKeptSkus * kMaxCapturedValues JSON values whatever the file holds.
namespace vh::pricebot::aws {

inline constexpr std::string_view kExtractFormat = "vaulthalla.aws-s3-offer-extract.v1";
inline constexpr std::size_t kMaxCapturedValues = 4096;
inline constexpr std::size_t kMaxKeptSkus = 256;

// trim_offer(offer, region, url=url) over an offer file read from `in`, which must be seekable (it is read twice:
// metadata first, then products and terms). Throws ParseError ("OfferExtractionError" for an unexpected offerCode,
// as the reference; "AttributeError"/"TypeError" where the reference would fail on a misshapen offer; "JSONDecodeError"
// for a file that is not JSON).
[[nodiscard]] json::Value trim_offer(std::istream& in, std::string_view region, std::string_view url);

// Checks one region's trimmed offers before the next region is fetched, as build_extract_bundle runs
// extract_region_prices: refresh passes a function that parses the single-region snapshot `snapshot` with the AWS
// parser, so a format drift fails the fetch with the parser's error. Throws to fail.
using RegionValidator = std::function<void(std::string_view region, std::string_view snapshot)>;

// build_extract_bundle over every region in sources::kAwsRegions: downloads (with retries) each offer into a
// temporary file under `scratch_dir` (removed afterwards), trims it, validates the region, and returns the snapshot
// bytes (stable JSON, the reference's stable_json_bytes(bundle)). `retrieved_at` is the bundle's "retrieved_at".
// Throws sources::FetchError for a failed download and ParseError (or what `validate` throws) otherwise.
[[nodiscard]] std::string fetch_bundle(Transport& transport, const Clock& clock, const std::filesystem::path& scratch_dir,
                                       std::string_view retrieved_at, const RegionValidator& validate);

// A snapshot of the given regions' trimmed offers ({region: {offer code: offer}}), without retrieved_at.
[[nodiscard]] std::string snapshot_bytes(const json::Value& regions);

}  // namespace vh::pricebot::aws
