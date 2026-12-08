// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/clock.hpp"
#include "pricebot/transport.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

// The `vaulthalla-price-bot` command line (the hosted daemon's; P3 adds `run`):
//
//   refresh [--live] [--provider KEY]          fetch, parse and store every provider (needs --live or PRICE_BOT_LIVE=1)
//   publish [--out DIR]                        write the signed artifacts from the stored state
//   check-sources (--live | --fixture-dir DIR) [--provider KEY]
//                                              parse each source and print the rates read; stores nothing
//   validate DIR [--public-key PATH]           check a published directory against a public key
//   keygen                                     write a new Ed25519 key pair; never overwrites
//   --version, --help
//
// Configuration comes from the environment, with the reference's variable names where they still apply:
//   PRICE_BOT_STATE_DIR                 state files (default data/state; replaces DATABASE_URL and PRICE_BOT_RAW_DIR)
//   PRICE_BOT_PUBLIC_DIR                publish --out default (default public/v1)
//   PRICE_BOT_SIGNING_PRIVATE_KEY_PATH  default .secrets/ed25519.key
//   PRICE_BOT_SIGNING_PUBLIC_KEY_PATH   default .secrets/ed25519.pub
//   PRICE_BOT_LIVE                      1/true/yes allows refresh without --live
// No .env file is read: the systemd unit (P3) supplies an EnvironmentFile.
//
// Exit status: 0 success; 1 a provider failed (refresh, after saving the ones that worked), a source failed to parse
// (check-sources), or publish/validate/keygen failed; 2 a usage error, or refresh without --live.
namespace vh::pricebot::cli {

using Environment = std::map<std::string, std::string>;

struct Services {
    // Created only by a command that fetches.
    std::function<std::unique_ptr<Transport>()> transport;
    const Clock* clock{nullptr};
    std::filesystem::path scratch_dir;  // AWS offer downloads
};

int run(const std::vector<std::string>& args, const Environment& environment, std::ostream& out, std::ostream& err,
        const Services& services);

// The configuration variables above, as set in this process.
[[nodiscard]] Environment process_environment();

}  // namespace vh::pricebot::cli
