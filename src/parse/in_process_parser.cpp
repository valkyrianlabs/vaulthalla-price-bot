// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/parse/html.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/regex.hpp"

#include <array>

namespace vh::pricebot::parse {

namespace {

using SourceParser = std::vector<RatingProfile> (*)(std::string_view, const ParseInputs&);
using ManualBuilder = std::vector<RatingProfile> (*)(const ParseInputs&);

struct Registered {
    ProviderEntry entry;
    SourceParser parse;     // fetched providers
    ManualBuilder manual;   // manual providers
};

constexpr std::size_t kPage = InProcessParser::kMaxPageBytes;

// In the reference's order (price_bot/providers/__init__.py, all_fetchers).
constexpr std::array<Registered, 9> kProviders{{
    {{"aws-s3", "AWS S3", true, InProcessParser::kMaxAwsSnapshotBytes}, &aws_s3_profiles, nullptr},
    {{"cloudflare-r2", "Cloudflare R2", true, kPage}, &cloudflare_r2_profiles, nullptr},
    {{"wasabi", "Wasabi", true, kPage}, &wasabi_profiles, nullptr},
    {{"backblaze-b2", "Backblaze B2", true, kPage}, &backblaze_b2_profiles, nullptr},
    {{"digitalocean-spaces", "DigitalOcean Spaces", true, kPage}, &digitalocean_spaces_profiles, nullptr},
    {{"storj", "Storj", true, kPage}, &storj_profiles, nullptr},
    {{"minio", "MinIO", false, 0}, nullptr, &minio_profiles},
    {{"ceph", "Ceph Object Gateway", false, 0}, nullptr, &ceph_profiles},
    {{"other", "Other S3-compatible", false, 0}, nullptr, &other_profiles},
}};

}  // namespace

const std::vector<ProviderEntry>& InProcessParser::providers() {
    static const std::vector<ProviderEntry> entries = [] {
        std::vector<ProviderEntry> out;
        for (const Registered& provider : kProviders) out.push_back(provider.entry);
        return out;
    }();
    return entries;
}

const std::vector<std::string_view>& InProcessParser::provider_keys() {
    static const std::vector<std::string_view> keys = [] {
        std::vector<std::string_view> out;
        for (const Registered& provider : kProviders) out.push_back(provider.entry.key);
        return out;
    }();
    return keys;
}

std::vector<RatingProfile> InProcessParser::parse(std::string_view provider_key, std::string_view payload,
                                                  const ParseInputs& inputs) const {
    for (const Registered& provider : kProviders) {
        if (provider.entry.key != provider_key) continue;
        if (provider.manual != nullptr) {
            // ManualProviderFetcher.build_profiles: there is nothing to parse.
            if (!payload.empty()) throw ParseError("RuntimeError", std::string(provider_key) + " has no price list to parse");
            return provider.manual(inputs);
        }
        if (payload.size() > provider.entry.max_payload_bytes) {
            throw ParseError::value_error("pricing source of " + std::to_string(payload.size()) + " bytes exceeds the " +
                                          std::to_string(provider.entry.max_payload_bytes) + "-byte limit for " +
                                          std::string(provider_key));
        }
        try {
            return provider.parse(payload, inputs);
        } catch (const DecimalError& error) {
            // A figure beyond what the exact decimal holds (more than 28 significant digits after arithmetic, or an
            // integer beyond 64 bits), where the reference would round or carry a big integer.
            throw ParseError("DecimalError", error.what());
        } catch (const RegexError& error) {
            throw ParseError("RegexError", error.what());
        }
    }
    throw ParseError::value_error("no parser for provider " + std::string(provider_key));
}

}  // namespace vh::pricebot::parse
