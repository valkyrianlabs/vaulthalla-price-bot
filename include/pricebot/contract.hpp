// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <array>
#include <string_view>

// The runtime contract between this executable and whatever supervises it (Vaulthalla Server's watchdog, systemd, a
// third party). Normative text: docs/runtime-contract.md. `vaulthalla-price-bot contract` prints these.
namespace vh::pricebot::contract {

// Changes only on an incompatible change to the commands, environment, exit codes, health.json or artifacts below.
inline constexpr int kVersion = 1;
// The published artifacts' schema_version (manifest.json and every profile).
inline constexpr std::string_view kArtifactFormat = "1.0";
// catalog.bundle.json's schema_version (publish.hpp kBundleSchemaVersion).
inline constexpr std::string_view kBundleFormat = "1.0";

inline constexpr std::array<std::string_view, 7> kCommands{"run",    "refresh", "publish", "validate",
                                                           "check-sources", "keygen", "contract"};

// `run`'s exit status (sysexits.h values). Any other status is a crash.
namespace exit_code {
inline constexpr int kStopped = 0;      // stopped by SIGTERM or SIGINT
inline constexpr int kUsage = 64;       // EX_USAGE: bad arguments
inline constexpr int kLockHeld = 75;    // EX_TEMPFAIL: another process holds the state directory's lock
inline constexpr int kCannotConfine = 77;  // EX_NOPERM: cannot confine itself (host/sandbox.hpp); nothing was fetched
inline constexpr int kConfig = 78;      // EX_CONFIG: bad environment, key or provider list; a restart will not help
}  // namespace exit_code

}  // namespace vh::pricebot::contract
