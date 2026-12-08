// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/models.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// What refresh remembers between runs, per provider: no database (vaulthalla-server#547). It replaces the reference's
// tables (price_profile, source_fetch_run, raw_price_snapshot) with the only things publish and the fallback rules
// read from them: the latest successful profiles and when they were fetched, the outcome of the latest attempt, and
// the payload they were parsed from.
namespace vh::pricebot {

struct ProviderState {
    std::string provider;

    // The latest successful refresh (or, for a manual provider, the latest refresh): every profile it produced, as
    // refresh stored them (source_mode, retrieved_at and source_url stamped, integrity finalized; no latest_attempt,
    // which publish adds). Empty when the provider was never fetched successfully.
    std::vector<RatingProfile> profiles{};
    std::optional<std::string> catalog_version{};  // of `profiles`

    // Live providers only, set together with `profiles`: when the payload was fetched, its sha256 and the payload
    // itself (the page as served, or the AWS snapshot).
    std::optional<std::string> retrieved_at{};
    std::optional<std::string> snapshot_sha256{};
    std::optional<std::string> payload{};

    // Live providers only: the latest attempt. failing_since survives across runs until an attempt succeeds.
    std::optional<LatestAttempt> latest_attempt{};
};

// A state file that cannot be used is the same as no state file ("never fetched"); `problem` says why, for the log.
struct StateLoad {
    std::optional<ProviderState> state;
    std::string problem;
};

class StateStore {
public:
    virtual ~StateStore() = default;
    [[nodiscard]] virtual StateLoad load(std::string_view provider) const = 0;
    // Throws on a write failure; the previous state then stays as it was.
    virtual void save(const ProviderState& state) = 0;
};

// One file per provider, <directory>/<provider>.json, replaced atomically (files::write_atomic):
//
//   {"format": "vaulthalla.price-bot.state.v1", "provider": "cloudflare-r2",
//    "catalog_version": "20261207T120000Z", "profiles": [<rating profile>, ...],
//    "retrieved_at": "2026-12-07T12:00:00Z", "snapshot_sha256": "<hex>", "payload_base64": "<base64>",
//    "latest_attempt": {"status": "failed", "attempted_at": ..., "failing_since": ..., "error": ...}}
//
// Keys without a value are left out. Loading checks the format, that the provider and every profile's provider match
// the file name, that every profile reads as a rating profile, and that the payload's sha256 is snapshot_sha256.
class FileStateStore final : public StateStore {
public:
    static constexpr std::string_view kFormat = "vaulthalla.price-bot.state.v1";

    explicit FileStateStore(std::filesystem::path directory) : directory_(std::move(directory)) {}

    [[nodiscard]] StateLoad load(std::string_view provider) const override;
    void save(const ProviderState& state) override;

    [[nodiscard]] std::filesystem::path path_for(std::string_view provider) const;

private:
    std::filesystem::path directory_;
};

// The state file's bytes, and back. state_from_bytes throws std::runtime_error naming what is wrong.
[[nodiscard]] std::string state_bytes(const ProviderState& state);
[[nodiscard]] ProviderState state_from_bytes(std::string_view bytes, std::string_view provider);

}  // namespace vh::pricebot
