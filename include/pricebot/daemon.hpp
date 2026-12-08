// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/clock.hpp"
#include "pricebot/host/sandbox.hpp"
#include "pricebot/json.hpp"
#include "pricebot/parser.hpp"
#include "pricebot/publish.hpp"
#include "pricebot/signing.hpp"
#include "pricebot/sources.hpp"
#include "pricebot/state.hpp"
#include "pricebot/stop.hpp"
#include "pricebot/transport.hpp"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// The daemon (`vaulthalla-price-bot run`): the hosted instance at storage-rates-api.vaulthalla.cloud under systemd, and
// the same executable run by Vaulthalla Server's watchdog on a self-hosting node (docs/runtime-contract.md). It opens no
// listener. It refreshes every provider, publishes, writes health.json and waits, over and over; nginx serves the files.
//
// The public directory it maintains:
//   releases/<UTC timestamp>/   one complete published artifact set each (publish.hpp), the newest kKeptReleases kept
//   current -> releases/<...>   the release being served, repointed atomically once a release is complete and valid
//   health.json                 the daemon's state (health_document), replaced atomically at start, after every cycle
//                               and at least once per refresh interval
// A reader following `current` therefore never sees a manifest that disagrees with its signature or its profiles.
namespace vh::pricebot::daemon {

// ╭──────────────────────────────── SETTINGS ────────────────────────────────╮

inline constexpr std::chrono::seconds kDefaultInterval = std::chrono::hours(24);
// The interval PRICE_BOT_REFRESH_INTERVAL may set. The upper bound keeps the longest jittered wait well inside the 72 h
// artifact expiry (kArtifactTtl), the lower one keeps the bot a polite scraper.
inline constexpr std::chrono::seconds kMinInterval = std::chrono::minutes(15);
inline constexpr std::chrono::seconds kMaxInterval = std::chrono::hours(48);
// Each wait between refreshes is the interval scaled by a factor in [1 - kJitter, 1 + kJitter].
inline constexpr double kJitter = 0.10;
// A cycle that throws is retried after kInitialBackoff, doubling up to kMaxBackoff.
inline constexpr std::chrono::seconds kInitialBackoff = std::chrono::minutes(1);
inline constexpr std::chrono::seconds kMaxBackoff = std::chrono::hours(1);

// "86400", "86400s", "90m", "24h" or "2d": a positive whole number of seconds, minutes, hours or days. nullopt for
// anything else (no fractions, signs, spaces or overflow). Range is the caller's business.
[[nodiscard]] std::optional<std::chrono::seconds> parse_interval(std::string_view text);

// The interval scaled by 1 - kJitter + 2 * kJitter * unit, rounded to whole seconds; `unit` is clamped to [0, 1].
[[nodiscard]] std::chrono::seconds jittered(std::chrono::seconds interval, double unit);

// ╭─────────────────────────────── SINGLE INSTANCE ──────────────────────────────╮

class LockHeld : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// An exclusive flock(2) on <state directory>/kFileName, held for the object's lifetime. `run`, `refresh` and `publish`
// take it, so a hand-run command never interleaves with the daemon. The state directory is created (0700) when
// missing. Throws LockHeld at once when another process (or another InstanceLock in this one) holds it, and
// std::system_error when the file cannot be opened.
class InstanceLock {
public:
    static constexpr std::string_view kFileName = "vaulthalla-price-bot.lock";

    explicit InstanceLock(const std::filesystem::path& state_dir);
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;
    ~InstanceLock();

private:
    int fd_{-1};
};

// ╭──────────────────────────────── RELEASES ────────────────────────────────╮

inline constexpr std::size_t kKeptReleases = 3;

struct ReleaseResult {
    PublishResult publish;
    std::string name;                         // releases/<name>
    std::vector<std::filesystem::path> pruned;  // release directories removed
};

// Publishes the stored state as a new release and serves it: writes the whole artifact set into
// <public_dir>/releases/<catalog_version_at(now)> (with "-1", "-2", ... when that name is taken), validates it against
// `verifier`, fsyncs every directory in it, then repoints <public_dir>/current (a temporary symlink renamed over it)
// and prunes all but the newest `keep` releases (never the one being served). A release that fails to publish or
// validate is removed and `current` is left as it was. Throws what publish and validate throw, and
// std::system_error. Only providers `coverage` covers are published.
ReleaseResult publish_release(const StateStore& state, const Signer& signer, const Verifier& verifier, const Clock& clock,
                              const std::filesystem::path& public_dir, std::size_t keep = kKeptReleases,
                              const sources::Coverage& coverage = {});

// The release `current` names ("20261207T120000Z"), or nullopt when there is none.
[[nodiscard]] std::optional<std::string> current_release(const std::filesystem::path& public_dir);

// ╭───────────────────────────────── HEALTH ─────────────────────────────────╮

enum class Status { starting, ok, degraded, failing };

struct HealthInputs {
    std::string version{};
    std::string commit{};  // empty: not known
    long long pid{0};
    Seconds started_at{};
    Seconds updated_at{};  // when this document was written
    std::optional<Seconds> last_refresh_at{};
    std::optional<Seconds> last_publish_at{};
    std::optional<Seconds> expires_at{};
    std::optional<Seconds> next_refresh_at{};
    bool published{false};  // the latest cycle published (false: nothing could be published)
    bool starting{false};   // no cycle has finished yet; with nothing published the status is "starting"
    sources::Coverage coverage{};  // the live providers listed under "providers"
    host::sandbox::Report sandbox{};  // the confinement in force
};

// health.json, as written to <public_dir>/health.json and served at /health:
//
//   {"format": "vaulthalla.price-bot.health.v1", "service": "vaulthalla-price-bot", "contract": 1,
//    "version": "0.1.0", "commit": "<hex>" | null, "pid": 1234,
//    "status": "starting" | "ok" | "degraded" | "failing",
//    "started_at": "...", "updated_at": "...", "last_refresh_at": "..." | null, "last_publish_at": "..." | null,
//    "expires_at": "..." | null, "next_refresh_at": "..." | null,
//    "providers": {"<provider>": {"status": "ok" | "failing" | "never_fetched" | "manual",
//                                 "retrieved_at": "..." | null, "failing_since": "..." | null}, ...},
//    "sandbox": {"landlock_abi": 4, "network_rules": true, "seccomp": true}}
//
// Per covered live provider (and every manual one): its latest attempt (ok or failing), retrieved_at of its latest
// successful fetch, failing_since while it fails; providers the coverage leaves out are not listed. status is
// "starting" before the first cycle has finished when nothing is being served yet, "ok" when the latest cycle published
// and every covered live provider's latest attempt succeeded, "degraded" when it published but some did not, "failing"
// when nothing could be published. Times are ISO 8601 UTC. "sandbox" is what confines the process (host/sandbox.hpp
// Report): the kernel's Landlock ABI, whether Landlock's TCP rules are applied, whether the seccomp filter is on.
// Never error text, host paths or anything secret: it is public.
[[nodiscard]] json::Value health_document(const HealthInputs& inputs, const StateStore& state);
[[nodiscard]] Status health_status(const json::Value& document);

// ╭────────────────────────────────── LOOP ──────────────────────────────────╮

struct Config {
    std::filesystem::path state_dir;
    std::filesystem::path public_dir;
    std::filesystem::path scratch_dir;  // AWS offer downloads
    std::chrono::seconds interval{kDefaultInterval};
    std::size_t keep_releases{kKeptReleases};
    sources::Coverage coverage{};  // PRICE_BOT_PROVIDERS: the live providers refreshed and published
    host::sandbox::Report sandbox{};  // the confinement the caller applied (health.json "sandbox")
};

struct Services {
    std::function<std::unique_ptr<Transport>()> transport;  // one per refresh
    const Parser& parser;
    const Signer& signer;
    const Verifier& verifier;  // checks each release before it is served
    const Clock& clock;
    const StopSignal& stop;
    std::function<double()> random_unit;  // uniform in [0, 1), for the jitter
    std::ostream& log;                    // one line per event (stderr, for journald)
};

// The loop, until `services.stop` is requested; the caller holds the InstanceLock. It writes health.json before anything
// else, after every cycle, and while waiting at least once per interval (a wait longer than the interval, which the
// jitter or a backoff can make, is cut into parts). On start it refreshes at once when
// no live provider has a recorded attempt or the newest attempt is at least one interval old; otherwise it publishes
// from the stored state at once and waits out the remainder (refreshing at once any live provider that has never been
// attempted, such as one a new version added). After every refresh it publishes, even when every fetch failed: the
// fallback profiles carry the failure and a fresh expires_at, so the 72 h expiry never lapses while the daemon runs.
// Each wait is the jittered interval. A cycle that throws is logged and retried (publish only, unless the refresh
// itself did not finish) after a backoff. Stopping is checked between providers and interrupts any wait or download;
// files are only ever replaced atomically. Returns 0.
int run(const Config& config, const Services& services);

}  // namespace vh::pricebot::daemon
