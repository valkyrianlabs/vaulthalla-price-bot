// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/clock.hpp"
#include "pricebot/transport.hpp"

#include <array>
#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// The compiled-in pricing sources, one per provider the reference knows (price_bot/providers/*.py, sources()), and
// the fetch helpers refresh uses. No other URL is ever fetched: a transport must refuse anything is_allowed_url
// rejects.
namespace vh::pricebot::sources {

enum class Kind {
    page,        // one pricing page (HTML or Markdown), the payload as served
    aws_offers,  // the AWS Price List offers, two per region, trimmed into one snapshot (aws_offers.hpp)
    manual,      // self-hosted software: no price list, nothing fetched
};

struct Source {
    std::string_view provider;      // "aws-s3", "cloudflare-r2", ...
    Kind kind;
    std::string_view url;           // provenance.source_url; for AWS the reference's "{region}" template
    std::string_view fixture_name;  // tests/fixtures/providers/<name> (check-sources --fixture-dir); empty for manual
};

// Every provider, in the reference's order (all_fetchers()).
[[nodiscard]] const std::vector<Source>& all();

// nullptr for an unknown provider key.
[[nodiscard]] const Source* find(std::string_view provider);

// Provider coverage (PRICE_BOT_PROVIDERS, docs/runtime-contract.md): the live providers a run fetches and publishes.
// Manual providers fetch nothing and are always covered. A live provider outside the coverage is neither fetched nor
// published; its stored state is kept as it is.
struct Coverage {
    std::optional<std::set<std::string, std::less<>>> live{};  // nullopt: every provider

    [[nodiscard]] bool covers(std::string_view provider) const;
};

// The variable's value: nullopt (unset) covers every provider; "" covers the manual providers only; otherwise
// comma-separated provider keys, each optionally surrounded by spaces. Throws std::invalid_argument for an unknown key or
// an empty item.
[[nodiscard]] Coverage parse_coverage(const std::optional<std::string>& value);

// The AWS regions and offer files (aws_offer.py: DEFAULT_REGIONS, OFFER_CODES).
inline constexpr std::array<std::string_view, 5> kAwsRegions{"us-east-1", "us-east-2", "us-west-2", "eu-west-1",
                                                             "eu-central-1"};
inline constexpr std::array<std::string_view, 2> kAwsOfferCodes{"AmazonS3", "AWSDataTransfer"};

// https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/<code>/current/<region>/index.json
[[nodiscard]] std::string aws_offer_url(std::string_view offer_code, std::string_view region);

// Whether `url` is one of the compiled-in sources: a page URL or one of the ten AWS offer URLs. Exact match.
[[nodiscard]] bool is_allowed_url(std::string_view url);

// Pages: the parse library's own input bound (InProcessParser::kMaxPageBytes). AWS offers: the reference's
// MAX_OFFER_BYTES (current regional offers are 0.5 to 1.5 MB; the bound refuses the multi-hundred-MB global file).
inline constexpr std::size_t kMaxPageBytes = 16u * 1024 * 1024;
inline constexpr std::size_t kMaxAwsOfferBytes = 64u * 1024 * 1024;
inline constexpr FetchLimits kPageLimits{kMaxPageBytes, std::chrono::seconds(60)};
inline constexpr FetchLimits kAwsOfferLimits{kMaxAwsOfferBytes, std::chrono::seconds(300)};

// The reference retries a fetch three times with exponential waits (tenacity); so does refresh, for transient
// failures only (FetchFailure::transient), waiting 1 s and then 2 s through the clock.
inline constexpr int kFetchAttempts = 3;

// A fetch that failed after its retries.
class FetchError : public std::runtime_error {
public:
    explicit FetchError(FetchFailure failure) : std::runtime_error(failure.message), failure_(std::move(failure)) {}
    [[nodiscard]] const FetchFailure& failure() const { return failure_; }
    [[nodiscard]] std::string describe() const { return failure_.describe(); }

private:
    FetchFailure failure_;
};

// One GET with retries. `begin` runs before every attempt so the receiver can discard a partial body. Enforces
// limits.max_bytes on what reaches `sink` even if the transport does not.
[[nodiscard]] std::expected<FetchInfo, FetchFailure> fetch_with_retries(Transport& transport, const Clock& clock,
                                                                        std::string_view url, const FetchLimits& limits,
                                                                        const std::function<void()>& begin,
                                                                        const BodySink& sink);

struct Fetched {
    FetchInfo info;
    std::string body;
};

// The whole body, with retries. Throws FetchError.
[[nodiscard]] Fetched fetch_bytes(Transport& transport, const Clock& clock, std::string_view url, const FetchLimits& limits);

}  // namespace vh::pricebot::sources
