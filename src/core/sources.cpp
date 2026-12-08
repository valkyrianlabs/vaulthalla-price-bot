// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/digest.hpp"
#include "pricebot/signing.hpp"
#include "pricebot/sources.hpp"

namespace vh::pricebot {

bool FetchFailure::transient() const {
    switch (kind) {
        case Kind::connect:
        case Kind::timeout: return true;
        case Kind::http_status: return http_status == 429 || (http_status >= 500 && http_status <= 599);
        default: return false;
    }
}

std::string FetchFailure::describe() const {
    // Named after the reference's httpx exceptions where one corresponds; too_large is the reference's own
    // ValueError ("<url> exceeded <n> bytes").
    std::string_view type;
    switch (kind) {
        case Kind::not_allowed: type = "URLNotAllowedError"; break;
        case Kind::connect: type = "ConnectError"; break;
        case Kind::timeout: type = "TimeoutException"; break;
        case Kind::http_status: type = "HTTPStatusError"; break;
        case Kind::too_large: type = "ValueError"; break;
        case Kind::aborted: type = "DownloadAborted"; break;
        case Kind::protocol: type = "TransportError"; break;
    }
    return std::string(type) + ": " + message;
}

std::string signature_file_bytes(std::string_view signature) { return base64_encode(signature) + "\n"; }

std::optional<std::string> read_signature_file(std::string_view contents) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (!contents.empty() && space(contents.front())) contents.remove_prefix(1);
    while (!contents.empty() && space(contents.back())) contents.remove_suffix(1);
    auto decoded = base64_decode(contents);
    if (!decoded || decoded->size() != 64) return std::nullopt;
    return decoded;
}

}  // namespace vh::pricebot

namespace vh::pricebot::sources {

namespace {

constexpr std::string_view kAwsTemplate =
    "https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/AmazonS3/current/{region}/index.json";

}  // namespace

const std::vector<Source>& all() {
    static const std::vector<Source> list{
        {"aws-s3", Kind::aws_offers, kAwsTemplate, "aws_s3.json"},
        {"cloudflare-r2", Kind::page, "https://developers.cloudflare.com/r2/platform/pricing/", "cloudflare_r2.md"},
        {"wasabi", Kind::page, "https://wasabi.com/pricing", "wasabi.html"},
        {"backblaze-b2", Kind::page, "https://www.backblaze.com/cloud-storage/pricing", "backblaze_b2.html"},
        {"digitalocean-spaces", Kind::page,
         "https://docs.digitalocean.com/products/spaces/details/pricing/index.html.md", "digitalocean_spaces.md"},
        {"storj", Kind::page, "https://storj.dev/dcs/pricing/simplified", "storj.html"},
        {"minio", Kind::manual, "", ""},
        {"ceph", Kind::manual, "", ""},
        {"other", Kind::manual, "", ""},
    };
    return list;
}

const Source* find(std::string_view provider) {
    for (const Source& source : all())
        if (source.provider == provider) return &source;
    return nullptr;
}

bool Coverage::covers(std::string_view provider) const {
    const Source* source = find(provider);
    if (source == nullptr) return false;
    return source->kind == Kind::manual || !live || live->contains(provider);
}

Coverage parse_coverage(const std::optional<std::string>& value) {
    if (!value) return {};
    Coverage out{.live = std::set<std::string, std::less<>>{}};
    if (value->empty()) return out;
    std::string_view rest = *value;
    for (;;) {
        const std::size_t comma = rest.find(',');
        std::string_view item = rest.substr(0, comma);
        while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
        while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
        if (item.empty()) throw std::invalid_argument("PRICE_BOT_PROVIDERS has an empty item in \"" + *value + "\"");
        const Source* source = find(item);
        if (source == nullptr) {
            std::string keys;
            for (const Source& known : all()) keys += (keys.empty() ? "" : ", ") + std::string(known.provider);
            throw std::invalid_argument("PRICE_BOT_PROVIDERS names an unknown provider '" + std::string(item) +
                                        "'. Expected some of: " + keys);
        }
        if (source->kind != Kind::manual) out.live->emplace(item);
        if (comma == std::string_view::npos) break;
        rest.remove_prefix(comma + 1);
    }
    return out;
}

std::string aws_offer_url(std::string_view offer_code, std::string_view region) {
    return "https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/" + std::string(offer_code) + "/current/" +
           std::string(region) + "/index.json";
}

bool is_allowed_url(std::string_view url) {
    for (const Source& source : all())
        if (source.kind == Kind::page && source.url == url) return true;
    for (const auto region : kAwsRegions)
        for (const auto code : kAwsOfferCodes)
            if (aws_offer_url(code, region) == url) return true;
    return false;
}

std::expected<FetchInfo, FetchFailure> fetch_with_retries(Transport& transport, const Clock& clock, std::string_view url,
                                                          const FetchLimits& limits, const std::function<void()>& begin,
                                                          const BodySink& sink) {
    if (!is_allowed_url(url))
        return std::unexpected(FetchFailure{FetchFailure::Kind::not_allowed, std::string(url) + " is not a compiled-in pricing source", 0});
    std::expected<FetchInfo, FetchFailure> result = std::unexpected(FetchFailure{});
    for (int attempt = 1; attempt <= kFetchAttempts; ++attempt) {
        if (attempt > 1) clock.sleep_for(std::chrono::seconds(1LL << (attempt - 2)));
        begin();
        std::size_t received = 0;
        bool over = false;
        result = transport.get(url, limits, [&](std::string_view chunk) {
            received += chunk.size();
            if (received > limits.max_bytes) {
                over = true;
                return false;
            }
            return sink(chunk);
        });
        if (over)
            return std::unexpected(FetchFailure{FetchFailure::Kind::too_large,
                                                std::string(url) + " exceeded " + std::to_string(limits.max_bytes) + " bytes", 0});
        if (result || !result.error().transient()) return result;
    }
    return result;
}

Fetched fetch_bytes(Transport& transport, const Clock& clock, std::string_view url, const FetchLimits& limits) {
    Fetched out;
    auto result = fetch_with_retries(
        transport, clock, url, limits, [&] { out.body.clear(); },
        [&](std::string_view chunk) {
            out.body.append(chunk);
            return true;
        });
    if (!result) throw FetchError(std::move(result.error()));
    out.info = std::move(*result);
    return out;
}

}  // namespace vh::pricebot::sources
