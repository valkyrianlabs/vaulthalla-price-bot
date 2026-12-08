// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/refresh.hpp"

#include "pricebot/aws_offers.hpp"
#include "pricebot/digest.hpp"
#include "pricebot/sources.hpp"

#include <stdexcept>
#include <system_error>

namespace vh::pricebot {

namespace {

// finalize_profile_integrity(profile): no signature reference yet, the hash of the profile with both blanked.
void finalize_integrity(RatingProfile& profile) {
    profile.integrity.signature_ref.clear();
    profile.integrity.content_sha256 = sha256_hex(rating_profile_hash_bytes(profile));
}

struct Fetch {
    std::string payload;
    std::string fetched_at;
};

Fetch fetch_live(const RefreshServices& services, const sources::Source& source) {
    if (source.kind == sources::Kind::aws_offers) {
        // build_extract_bundle(retrieved_at=utc_now_iso()): the time is read before the downloads, and each region is
        // validated with the AWS parser before the next is fetched.
        const std::string retrieved_at = iso_utc(services.clock.now());
        const ParseInputs check{retrieved_at, "check", "check"};
        std::string payload = aws::fetch_bundle(services.transport, services.clock, services.scratch_dir, retrieved_at,
                                                [&](std::string_view, std::string_view snapshot) {
                                                    (void)services.parser.parse(source.provider, snapshot, check);
                                                });
        return {std::move(payload), iso_utc(services.clock.now())};
    }
    sources::Fetched fetched = sources::fetch_bytes(services.transport, services.clock, source.url, sources::kPageLimits);
    return {std::move(fetched.body), iso_utc(services.clock.now())};
}

std::string describe(const std::exception_ptr& error) {
    try {
        std::rethrow_exception(error);
    } catch (const ParseError& e) {
        return e.describe();
    } catch (const sources::FetchError& e) {
        return e.describe();
    } catch (const std::system_error& e) {
        return std::string("OSError: ") + e.what();
    } catch (const std::exception& e) {
        return std::string("Error: ") + e.what();
    } catch (...) {
        return "Error: unknown failure";
    }
}

}  // namespace

std::vector<std::string> RefreshReport::failed() const {
    std::vector<std::string> out;
    for (const ProviderRefresh& p : providers)
        if (p.outcome == RefreshOutcome::failed) out.push_back(p.provider);
    return out;
}

std::string truncate_code_points(std::string_view text, std::size_t count) {
    std::size_t at = 0;
    for (std::size_t n = 0; n < count && at < text.size(); ++n) {
        const auto lead = static_cast<unsigned char>(text[at]);
        std::size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xe ? 3 : (lead >> 3) == 0x1e ? 4 : 1;
        if (at + length > text.size()) length = 1;
        for (std::size_t i = 1; i < length; ++i)
            if ((static_cast<unsigned char>(text[at + i]) & 0xc0) != 0x80) length = 1;
        at += length;
    }
    return std::string(text.substr(0, at));
}

std::vector<std::string> selected_providers(const std::optional<std::string>& provider) {
    std::vector<std::string> out;
    for (const sources::Source& source : sources::all())
        if (!provider || source.provider == *provider) out.emplace_back(source.provider);
    if (out.empty()) {
        std::string keys;
        for (const sources::Source& source : sources::all()) keys += (keys.empty() ? "" : ", ") + std::string(source.provider);
        throw std::invalid_argument("Unknown provider '" + *provider + "'. Expected one of: " + keys);
    }
    return out;
}

RefreshReport refresh(const RefreshServices& services, const RefreshOptions& options) {
    RefreshReport report;
    std::vector<std::string> providers = selected_providers(options.provider);
    if (options.provider && !options.coverage.covers(*options.provider))
        throw std::invalid_argument("provider '" + *options.provider + "' is not covered by PRICE_BOT_PROVIDERS");
    std::erase_if(providers, [&](const std::string& key) { return !options.coverage.covers(key); });
    report.catalog_version = catalog_version_at(services.clock.now());

    const auto stopping = [&] { return options.stop_requested && options.stop_requested(); };

    for (const std::string& key : providers) {
        const sources::Source& source = *sources::find(key);
        ProviderRefresh outcome{.provider = key};
        if (stopping()) {
            outcome.outcome = RefreshOutcome::stopped;
            report.providers.push_back(std::move(outcome));
            continue;
        }
        StateLoad previous = services.state.load(key);
        outcome.state_problem = previous.problem;
        ProviderState state = previous.state.value_or(ProviderState{.provider = key});

        if (source.kind == sources::Kind::manual) {
            try {
                std::vector<RatingProfile> profiles =
                    services.parser.parse(key, "", {iso_utc(services.clock.now()), report.catalog_version, ""});
                for (RatingProfile& profile : profiles) finalize_integrity(profile);
                outcome.profile_count = profiles.size();
                services.state.save(ProviderState{.provider = key, .profiles = std::move(profiles),
                                                  .catalog_version = report.catalog_version});
                outcome.outcome = RefreshOutcome::manual;
            } catch (...) {
                outcome.error = truncate_code_points(describe(std::current_exception()), kMaxErrorCodePoints);
            }
            report.providers.push_back(std::move(outcome));
            continue;
        }

        // One provider's broken source (a page that changed shape, a network error) must not keep the others from
        // refreshing; its latest successful profiles stay, marked with the failure at publish time.
        try {
            Fetch fetch = fetch_live(services, source);
            const std::string sha = sha256_hex(fetch.payload);
            std::vector<RatingProfile> profiles =
                services.parser.parse(key, fetch.payload, {iso_utc(services.clock.now()), report.catalog_version, sha});
            for (RatingProfile& profile : profiles) {
                // profiles_from(): where and when the rates were read.
                profile.effective_at = fetch.fetched_at;
                profile.provenance.source_mode = SourceMode::live;
                profile.provenance.retrieved_at = fetch.fetched_at;
                profile.provenance.source_url = std::string(source.url);
                finalize_integrity(profile);
            }
            outcome.profile_count = profiles.size();
            ProviderState next{
                .provider = key,
                .profiles = std::move(profiles),
                .catalog_version = report.catalog_version,
                .retrieved_at = fetch.fetched_at,
                .snapshot_sha256 = sha,
                .payload = std::move(fetch.payload),
                .latest_attempt = LatestAttempt{AttemptStatus::succeeded, fetch.fetched_at, std::nullopt, std::nullopt},
            };
            services.state.save(next);
            outcome.outcome = RefreshOutcome::stored;
            outcome.snapshot_sha256 = sha;
        } catch (...) {
            outcome.profile_count = 0;
            if (stopping()) {
                outcome.outcome = RefreshOutcome::stopped;
                report.providers.push_back(std::move(outcome));
                continue;
            }
            outcome.error = truncate_code_points(describe(std::current_exception()), kMaxErrorCodePoints);
            const std::string now = iso_utc(services.clock.now());
            const bool already_failing = state.latest_attempt && state.latest_attempt->status == AttemptStatus::failed &&
                                         state.latest_attempt->failing_since;
            state.latest_attempt = LatestAttempt{AttemptStatus::failed, now,
                                                 already_failing ? state.latest_attempt->failing_since : now, outcome.error};
            try {
                services.state.save(state);
            } catch (...) {
                outcome.error = truncate_code_points(outcome.error + "; and the failure was not recorded: " +
                                                         describe(std::current_exception()),
                                                     kMaxErrorCodePoints);
            }
        }
        report.providers.push_back(std::move(outcome));
    }
    return report;
}

}  // namespace vh::pricebot
