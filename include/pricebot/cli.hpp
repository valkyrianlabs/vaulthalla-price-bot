// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/clock.hpp"
#include "pricebot/host/sandbox.hpp"
#include "pricebot/json.hpp"
#include "pricebot/stop.hpp"
#include "pricebot/transport.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

// The `vaulthalla-price-bot` command line. What a supervising process relies on (contract, exit codes, health.json,
// key delivery, provider coverage) is docs/runtime-contract.md.
//
//   run                                        the daemon: refresh, publish, wait, until SIGTERM/SIGINT (daemon.hpp)
//   refresh [--live] [--provider KEY]          fetch, parse and store every provider (needs --live or PRICE_BOT_LIVE=1)
//   publish [--out DIR | --release]            write the signed artifacts from the stored state; --release publishes
//                                              into PRICE_BOT_PUBLIC_DIR as the daemon does (releases/, current)
//   check-sources (--live | --fixture-dir DIR) [--provider KEY]
//                                              parse each source and print the rates read; stores nothing
//   validate (DIR | --bundle FILE) [--public-key PATH]
//                                              check a published directory (and its catalog.bundle.json, when present),
//                                              or a catalog bundle on its own, against a public key
//   keygen                                     write a new Ed25519 key pair; never overwrites
//   contract                                   print the runtime contract as one line of JSON (contract_document)
//   --version, --help
//
// Configuration comes from the environment, with the reference's variable names where they still apply:
//   PRICE_BOT_STATE_DIR                 state files and the instance lock (default data/state; replaces DATABASE_URL
//                                       and PRICE_BOT_RAW_DIR)
//   PRICE_BOT_PUBLIC_DIR                publish --out default, and where run and publish --release keep releases/,
//                                       current and health.json (default public/v1)
//   PRICE_BOT_SIGNING_PRIVATE_KEY_PATH  default .secrets/ed25519.key
//   PRICE_BOT_SIGNING_PRIVATE_KEY_FD    an inherited descriptor to read the PEM private key from once, then close;
//                                       instead of the path (setting both is a configuration error)
//   PRICE_BOT_SIGNING_PUBLIC_KEY_PATH   optional: when set, run and publish refuse a private key it is not the public
//                                       half of; validate --public-key and keygen default to .secrets/ed25519.pub
//   PRICE_BOT_PROVIDERS                 comma-separated live providers that run, refresh and publish fetch and publish
//                                       (manual providers always); unset: every provider; set and empty: manual only
//   PRICE_BOT_LIVE                      1/true/yes allows refresh without --live (run always fetches live)
//   PRICE_BOT_REFRESH_INTERVAL          run's refresh interval: seconds, or 90m / 24h / 2d (default 24h, 15m to 48h)
//   TMPDIR                              AWS offer downloads; default <state>/scratch, never the system temp directory
// No .env file is read: the systemd unit (deploy/systemd/) sets the environment.
//
// run, refresh and publish hold an exclusive lock on <state>/vaulthalla-price-bot.lock, so a command run by hand never
// interleaves with the daemon: the second one fails at once.
//
// run, refresh and check-sources confine themselves (host/sandbox.hpp) before their first request or parse, and refuse
// to go on when they cannot. publish, validate, keygen and contract fetch nothing and parse no pricing page: they read
// files the bot wrote or a signed bundle, and are not confined.
//
// Exit status of run (contract.hpp): 0 stopped by a signal; 64 usage error; 75 the lock is held; 77 cannot confine
// itself; 78 configuration error (environment, key, provider list); anything else a crash.
// Every other command: 0 success; 1 a provider failed (refresh, after saving the ones that worked), a source failed to
// parse (check-sources), publish/validate/keygen failed, a configuration error, the lock is held, or refresh or
// check-sources cannot confine itself; 2 a usage error (an unknown --provider or one PRICE_BOT_PROVIDERS leaves out
// included), or refresh without --live.
namespace vh::pricebot::cli {

using Environment = std::map<std::string, std::string>;

struct Services {
    // Created only by a command that fetches.
    std::function<std::unique_ptr<Transport>()> transport;
    const Clock* clock{nullptr};
    std::filesystem::path scratch_dir;  // AWS offer downloads; empty: TMPDIR, else <state>/scratch
    // run: the stop request (main routes SIGTERM/SIGINT to it) and the jitter's randomness (uniform in [0, 1)).
    // Null/empty: a stop that is never requested, and a seeded std::mt19937_64.
    const StopSignal* stop{nullptr};
    std::function<double()> random_unit{};
    // Confines the process to a policy (host::sandbox::apply in the executable). Empty: no confinement exists, so the
    // commands that need it refuse to run.
    std::function<host::sandbox::Report(const host::sandbox::Policy&)> confine{};
};

int run(const std::vector<std::string>& args, const Environment& environment, std::ostream& out, std::ostream& err,
        const Services& services);

// {"contract": 1, "artifact_format": "1.0", "bundle": "1.0", "version": "<x.y.z>", "commit": "<hex>" | null,
//  "commands": [...], "sandbox": "landlock+seccomp" | "none"}: what `contract` prints (sorted keys, one line).
[[nodiscard]] json::Value contract_document();

// The configuration variables above, as set in this process (a variable set to "" included).
[[nodiscard]] Environment process_environment();

}  // namespace vh::pricebot::cli
