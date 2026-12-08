// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/clock.hpp"
#include "pricebot/parser.hpp"
#include "pricebot/sources.hpp"
#include "pricebot/state.hpp"
#include "pricebot/transport.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// `refresh --live` (price_bot/cli.py, refresh), less the database: every provider fetched, parsed and stored on its
// own. Semantics are the reference's:
//   - a failed fetch or parse keeps the provider's latest successful profiles and records the failure; failing_since
//     is the first of the consecutive failed attempts and persists across runs;
//   - a provider never fetched successfully has no profiles to publish;
//   - a success replaces every stored profile of the provider, so a storage class it stops listing is dropped;
//   - manual providers fetch nothing and store their rate-less profiles;
//   - each provider's state is saved as soon as it is done, so one provider's failure (or a crash) never undoes
//     another's success.
namespace vh::pricebot {

struct RefreshServices {
    Transport& transport;
    const Parser& parser;
    StateStore& state;
    const Clock& clock;
    std::filesystem::path scratch_dir;  // AWS offer downloads (temporary files, removed afterwards)
};

struct RefreshOptions {
    std::optional<std::string> provider;  // only this one (--provider)
    // Asked before each provider and after a failed attempt (the daemon's stop signal). Once it returns true, the
    // providers not yet started are not attempted, and an attempt that failed is not recorded as a failure (a
    // shutdown that aborted a download says nothing about the source): both report RefreshOutcome::stopped and leave
    // their state as it was.
    std::function<bool()> stop_requested{};
    // PRICE_BOT_PROVIDERS: live providers outside it are not attempted and are left out of the report. A `provider`
    // outside it is refused (std::invalid_argument).
    sources::Coverage coverage{};
};

enum class RefreshOutcome { manual, stored, failed, stopped };

struct ProviderRefresh {
    std::string provider;
    RefreshOutcome outcome{RefreshOutcome::failed};
    std::size_t profile_count{0};
    std::string snapshot_sha256{};  // stored
    std::string error{};            // failed: "<Type>: <message>", as recorded (at most kMaxErrorCodePoints)
    std::string state_problem{};    // the provider's previous state file was unusable and was ignored
};

struct RefreshReport {
    std::string catalog_version;
    std::vector<ProviderRefresh> providers;

    [[nodiscard]] std::vector<std::string> failed() const;
};

// The reference stores error[:500]: 500 code points.
inline constexpr std::size_t kMaxErrorCodePoints = 500;

// Throws std::invalid_argument for an unknown options.provider (the reference's message) or one the coverage leaves out.
[[nodiscard]] RefreshReport refresh(const RefreshServices& services, const RefreshOptions& options = {});

// The first `count` code points of UTF-8 `text` (an invalid byte counts as one).
[[nodiscard]] std::string truncate_code_points(std::string_view text, std::size_t count);

// selected_fetchers(): every provider, or the one named. Throws std::invalid_argument naming the known keys.
[[nodiscard]] std::vector<std::string> selected_providers(const std::optional<std::string>& provider);

}  // namespace vh::pricebot
