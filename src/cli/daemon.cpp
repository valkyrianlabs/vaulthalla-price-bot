// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/daemon.hpp"

#include "pricebot/contract.hpp"
#include "pricebot/files.hpp"
#include "pricebot/host/openssl_signing.hpp"
#include "pricebot/models.hpp"
#include "pricebot/refresh.hpp"
#include "pricebot/sources.hpp"
#include "pricebot/version.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <random>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace vh::pricebot::daemon {

namespace {

constexpr std::string_view kCurrent = "current";
constexpr std::string_view kReleases = "releases";
constexpr std::string_view kTemporaryPrefix = ".current.tmp-";
constexpr std::string_view kHealthFile = "health.json";
constexpr std::string_view kHealthFormat = "vaulthalla.price-bot.health.v1";

[[noreturn]] void fail(const std::string& what, const std::filesystem::path& path, int error = errno) {
    throw std::system_error(error, std::generic_category(), what + " " + path.string());
}

std::string random_suffix() {
    static thread_local std::mt19937_64 random{std::random_device{}()};
    static constexpr char kHex[] = "0123456789abcdef";
    std::uint64_t value = random();
    std::string out(16, '0');
    for (char& c : out) {
        c = kHex[value & 0xf];
        value >>= 4;
    }
    return out;
}

std::string format_duration(std::chrono::seconds duration) {
    const long long s = duration.count();
    if (s != 0 && s % 3600 == 0) return std::to_string(s / 3600) + "h";
    if (s != 0 && s % 60 == 0) return std::to_string(s / 60) + "m";
    return std::to_string(s) + "s";
}

// ── releases ──

// Every directory in the tree, so the entries publish created (profile directories included) are durable before
// `current` points at them. The files themselves were fsynced as they were written (files::write_atomic).
void fsync_tree(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> directories{root};
    for (auto it = std::filesystem::recursive_directory_iterator(root); it != std::filesystem::recursive_directory_iterator(); ++it)
        if (it->is_directory() && !it->is_symlink()) directories.push_back(it->path());
    for (const auto& directory : directories) files::fsync_directory(directory);
}

// A temporary symlink left by a crash between symlink(2) and rename(2).
void remove_stale_temporaries(const std::filesystem::path& public_dir) {
    std::vector<std::filesystem::path> stale;
    for (const auto& entry : std::filesystem::directory_iterator(public_dir))
        if (entry.path().filename().string().starts_with(kTemporaryPrefix)) stale.push_back(entry.path());
    for (const auto& path : stale) std::filesystem::remove(path);
}

void repoint_current(const std::filesystem::path& public_dir, const std::string& name) {
    const std::filesystem::path target = std::filesystem::path(kReleases) / name;
    const std::filesystem::path current = public_dir / kCurrent;
    std::filesystem::path temporary;
    for (int attempt = 0;; ++attempt) {
        temporary = public_dir / (std::string(kTemporaryPrefix) + random_suffix());
        if (::symlink(target.c_str(), temporary.c_str()) == 0) break;
        if (errno != EEXIST || attempt >= 16) fail("cannot create symlink", temporary);
    }
    if (::rename(temporary.c_str(), current.c_str()) != 0) {
        const int error = errno;
        ::unlink(temporary.c_str());
        fail("cannot repoint", current, error);
    }
    files::fsync_directory(public_dir);
}

std::vector<std::filesystem::path> prune(const std::filesystem::path& public_dir, std::size_t keep, const std::string& serving) {
    const auto releases = public_dir / kReleases;
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(releases))
        if (entry.is_directory() && !entry.is_symlink()) names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end(), std::greater<>());
    std::vector<std::filesystem::path> removed;
    for (std::size_t i = keep; i < names.size(); ++i) {
        if (names[i] == serving) continue;
        std::filesystem::remove_all(releases / names[i]);
        removed.push_back(releases / names[i]);
    }
    return removed;
}

// ── state ──

struct StateSummary {
    std::optional<Seconds> newest_attempt;
    std::vector<std::string> never_attempted;  // live providers without a recorded attempt
};

StateSummary summarize(const StateStore& state, const sources::Coverage& coverage) {
    StateSummary out;
    for (const sources::Source& source : sources::all()) {
        if (source.kind == sources::Kind::manual || !coverage.covers(source.provider)) continue;
        const StateLoad load = state.load(source.provider);
        if (!load.state || !load.state->latest_attempt) {
            out.never_attempted.emplace_back(source.provider);
            continue;
        }
        if (const auto at = parse_iso_utc(load.state->latest_attempt->attempted_at))
            out.newest_attempt = out.newest_attempt ? std::max(*out.newest_attempt, *at) : *at;
    }
    return out;
}

// What the release being served says about itself, so health.json is complete from the first cycle on even when that
// cycle cannot publish.
void seed_from_current(const std::filesystem::path& public_dir, HealthInputs& health) {
    try {
        const Manifest manifest = parse_manifest(files::read(public_dir / kCurrent / "manifest.json"));
        if (const auto generated = parse_iso_utc(manifest.generated_at)) {
            health.last_publish_at = *generated;
            health.expires_at = *generated + kArtifactTtl;
        }
    } catch (const std::exception&) {
        // Nothing served yet, or something unreadable: the first publish replaces it.
    }
}

json::Value time_value(const std::optional<Seconds>& time) { return time ? json::Value(iso_utc(*time)) : json::Value(nullptr); }

json::Value optional_value(const std::optional<std::string>& text) { return text ? json::Value(*text) : json::Value(nullptr); }

// ── the loop's parts ──

// The daemon's transport: refuses to start a download once a stop is requested and abandons one in progress at its
// next chunk.
class StoppableTransport final : public Transport {
public:
    StoppableTransport(std::unique_ptr<Transport> inner, const StopSignal& stop) : inner_(std::move(inner)), stop_(stop) {}

    std::expected<FetchInfo, FetchFailure> get(std::string_view url, const FetchLimits& limits, const BodySink& sink) override {
        if (stop_.stop_requested()) return std::unexpected(FetchFailure{FetchFailure::Kind::aborted, "stopping", 0});
        return inner_->get(url, limits, [&](std::string_view chunk) { return !stop_.stop_requested() && sink(chunk); });
    }

private:
    std::unique_ptr<Transport> inner_;
    const StopSignal& stop_;
};

// The daemon's clock: the fetch retries' sleeps end early when a stop is requested.
class StoppableClock final : public Clock {
public:
    StoppableClock(const Clock& base, const StopSignal& stop) : base_(base), stop_(stop) {}
    [[nodiscard]] Seconds now() const override { return base_.now(); }
    void sleep_for(std::chrono::seconds duration) const override { (void)base_.wait_for(duration, stop_); }
    bool wait_for(std::chrono::seconds duration, const StopSignal& stop) const override { return base_.wait_for(duration, stop); }

private:
    const Clock& base_;
    const StopSignal& stop_;
};

// Refreshes every provider (`only` empty) or just the ones named. Returns false when a stop cut it short.
bool refresh_step(const Config& config, const Services& services, const Clock& clock, StateStore& state,
                  const std::vector<std::string>& only) {
    std::filesystem::create_directories(config.scratch_dir);
    StoppableTransport transport(services.transport(), services.stop);
    const RefreshServices refresh_services{transport, services.parser, state, clock, config.scratch_dir};
    const auto stop_requested = [&] { return services.stop.stop_requested(); };
    std::vector<ProviderRefresh> outcomes;
    if (only.empty()) {
        services.log << "refresh: every provider\n";
        RefreshReport report =
            refresh(refresh_services, {.provider = std::nullopt, .stop_requested = stop_requested, .coverage = config.coverage});
        outcomes = std::move(report.providers);
    } else {
        for (const std::string& provider : only) {
            services.log << "refresh: " << provider << " (no attempt recorded yet)\n";
            RefreshReport report =
                refresh(refresh_services, {.provider = provider, .stop_requested = stop_requested, .coverage = config.coverage});
            for (ProviderRefresh& outcome : report.providers) outcomes.push_back(std::move(outcome));
        }
    }
    std::size_t stored = 0, failed = 0;
    bool stopped = false;
    for (const ProviderRefresh& p : outcomes) {
        if (!p.state_problem.empty()) services.log << "refresh: warning: " << p.state_problem << '\n';
        switch (p.outcome) {
            case RefreshOutcome::manual:
                break;
            case RefreshOutcome::stored:
                ++stored;
                services.log << "refresh: " << p.provider << ": stored " << p.profile_count << " profile(s), snapshot "
                             << p.snapshot_sha256.substr(0, 12) << '\n';
                break;
            case RefreshOutcome::failed:
                ++failed;
                services.log << "refresh: " << p.provider << ": failed, keeping its latest successful profiles: " << p.error
                             << '\n';
                break;
            case RefreshOutcome::stopped:
                stopped = true;
                break;
        }
    }
    if (stopped) {
        services.log << "refresh: stopped before every provider was done\n";
        return false;
    }
    services.log << "refresh: done, " << stored << " stored, " << failed << " failed\n";
    return true;
}

void write_health(const std::filesystem::path& public_dir, HealthInputs& inputs, const StateStore& state, const Clock& clock,
                  std::ostream& log) {
    inputs.updated_at = clock.now();
    try {
        const json::Value document = health_document(inputs, state);
        files::write_atomic(public_dir / kHealthFile, json::artifact_bytes(document), 0644);
        log << "health: " << document.at("status").get<std::string>() << '\n';
    } catch (const std::exception& error) {
        log << "health: cannot write " << kHealthFile << ": " << error.what() << '\n';
    }
}

}  // namespace

// ╭──────────────────────────────── SETTINGS ────────────────────────────────╮

std::optional<std::chrono::seconds> parse_interval(std::string_view text) {
    if (text.empty()) return std::nullopt;
    long long unit = 1;
    switch (text.back()) {
        case 's': unit = 1; break;
        case 'm': unit = 60; break;
        case 'h': unit = 3600; break;
        case 'd': unit = 86400; break;
        default:
            if (text.back() < '0' || text.back() > '9') return std::nullopt;
            unit = 0;
    }
    if (unit != 0) text.remove_suffix(1);
    else unit = 1;
    // At most 12 digits, so the product stays far inside long long.
    if (text.empty() || text.size() > 12) return std::nullopt;
    long long value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + (c - '0');
    }
    if (value <= 0) return std::nullopt;
    return std::chrono::seconds(value * unit);
}

std::chrono::seconds jittered(std::chrono::seconds interval, double unit) {
    if (std::isnan(unit)) unit = 0.5;
    unit = std::clamp(unit, 0.0, 1.0);
    const double factor = 1.0 - kJitter + 2.0 * kJitter * unit;
    return std::chrono::seconds(std::llround(static_cast<double>(interval.count()) * factor));
}

// ╭─────────────────────────────── SINGLE INSTANCE ──────────────────────────────╮

InstanceLock::InstanceLock(const std::filesystem::path& state_dir) {
    std::error_code ec;
    if (!std::filesystem::exists(state_dir, ec)) {
        if (state_dir.has_parent_path()) std::filesystem::create_directories(state_dir.parent_path());
        if (::mkdir(state_dir.c_str(), 0700) != 0 && errno != EEXIST) fail("cannot create state directory", state_dir);
    }
    const auto path = state_dir / kFileName;
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd_ < 0) fail("cannot open lock file", path);
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        const int error = errno;
        ::close(fd_);
        fd_ = -1;
        if (error == EWOULDBLOCK)
            throw LockHeld("another vaulthalla-price-bot process holds " + path.string() +
                           " (the daemon, or a refresh or publish run by hand): stop it first");
        fail("cannot lock", path, error);
    }
}

InstanceLock::~InstanceLock() {
    if (fd_ >= 0) ::close(fd_);
}

// ╭──────────────────────────────── RELEASES ────────────────────────────────╮

ReleaseResult publish_release(const StateStore& state, const Signer& signer, const Verifier& verifier, const Clock& clock,
                              const std::filesystem::path& public_dir, std::size_t keep, const sources::Coverage& coverage) {
    keep = std::max<std::size_t>(keep, 1);
    const auto releases = public_dir / kReleases;
    std::filesystem::create_directories(releases);
    remove_stale_temporaries(public_dir);

    const std::string base = catalog_version_at(clock.now());
    ReleaseResult result;
    std::filesystem::path directory;
    for (int n = 0;; ++n) {
        result.name = n == 0 ? base : base + "-" + std::to_string(n);
        directory = releases / result.name;
        if (::mkdir(directory.c_str(), 0755) == 0) break;
        if (errno != EEXIST || n >= 1000) fail("cannot create release directory", directory);
    }
    try {
        // Bind a new RAM-only profile key to this exact manifest. The publisher id survives rotation.
        const auto profiles = host::OpenSslSigner::generate();
        result.publish = publish(state, signer, clock, directory, coverage, &profiles);
        (void)validate(directory, verifier);
        fsync_tree(directory);
        files::fsync_directory(releases);
    } catch (...) {
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
        throw;
    }
    repoint_current(public_dir, result.name);
    result.pruned = prune(public_dir, keep, result.name);
    return result;
}

std::optional<std::string> current_release(const std::filesystem::path& public_dir) {
    std::error_code ec;
    const auto target = std::filesystem::read_symlink(public_dir / kCurrent, ec);
    if (ec || target.parent_path() != kReleases || target.filename().empty()) return std::nullopt;
    return target.filename().string();
}

// ╭───────────────────────────────── HEALTH ─────────────────────────────────╮

json::Value health_document(const HealthInputs& inputs, const StateStore& state) {
    json::Value providers = json::Value::object();
    bool every_live_ok = true;
    for (const sources::Source& source : sources::all()) {
        if (!inputs.coverage.covers(source.provider)) continue;
        json::Value entry = {{"status", "manual"}, {"retrieved_at", nullptr}, {"failing_since", nullptr}};
        if (source.kind != sources::Kind::manual) {
            const StateLoad load = state.load(source.provider);
            const auto& provider_state = load.state;
            if (!provider_state || !provider_state->latest_attempt) {
                entry["status"] = "never_fetched";
                every_live_ok = false;
            } else if (provider_state->latest_attempt->status == AttemptStatus::succeeded) {
                entry["status"] = "ok";
            } else {
                entry["status"] = "failing";
                entry["failing_since"] = optional_value(provider_state->latest_attempt->failing_since);
                every_live_ok = false;
            }
            if (provider_state) entry["retrieved_at"] = optional_value(provider_state->retrieved_at);
        }
        providers[std::string(source.provider)] = std::move(entry);
    }
    const char* status = !inputs.published ? (inputs.starting ? "starting" : "failing") : every_live_ok ? "ok" : "degraded";
    return {
        {"format", kHealthFormat},
        {"service", "vaulthalla-price-bot"},
        {"contract", contract::kVersion},
        {"version", inputs.version},
        {"commit", inputs.commit.empty() ? json::Value(nullptr) : json::Value(inputs.commit)},
        {"pid", inputs.pid},
        {"status", status},
        {"started_at", iso_utc(inputs.started_at)},
        {"updated_at", iso_utc(inputs.updated_at)},
        {"last_refresh_at", time_value(inputs.last_refresh_at)},
        {"last_publish_at", time_value(inputs.last_publish_at)},
        {"expires_at", time_value(inputs.expires_at)},
        {"next_refresh_at", time_value(inputs.next_refresh_at)},
        {"providers", std::move(providers)},
        {"sandbox",
         {{"landlock_abi", inputs.sandbox.landlock_abi},
          {"network_rules", inputs.sandbox.network},
          {"seccomp", inputs.sandbox.seccomp}}},
    };
}

Status health_status(const json::Value& document) {
    const std::string status = document.at("status").get<std::string>();
    if (status == "starting") return Status::starting;
    return status == "ok" ? Status::ok : status == "degraded" ? Status::degraded : Status::failing;
}

// ╭────────────────────────────────── LOOP ──────────────────────────────────╮

int run(const Config& config, const Services& services) {
    std::ostream& log = services.log;
    const StoppableClock clock(services.clock, services.stop);
    FileStateStore state(config.state_dir);
    std::filesystem::create_directories(config.public_dir);

    HealthInputs health{.version = std::string(version()),
                        .commit = std::string(commit()),
                        .pid = static_cast<long long>(::getpid()),
                        .started_at = clock.now(),
                        .starting = true,
                        .coverage = config.coverage,
                        .sandbox = config.sandbox};
    seed_from_current(config.public_dir, health);
    // A release from an earlier run is still being served until this run replaces it.
    health.published = health.last_publish_at.has_value();
    log << "vaulthalla-price-bot " << health.version << (health.commit.empty() ? "" : " (commit " + health.commit + ")")
        << " starting: refresh every " << format_duration(config.interval) << " (jitter "
        << static_cast<int>(kJitter * 100) << "%)\n";

    write_health(config.public_dir, health, state, clock, log);

    const StateSummary summary = summarize(state, config.coverage);
    const Seconds start = clock.now();
    bool refresh_due = !summary.newest_attempt || start - *summary.newest_attempt >= config.interval;
    std::vector<std::string> catch_up;
    Seconds next_refresh = start;
    if (refresh_due) {
        log << (summary.newest_attempt ? "state is older than the interval (latest attempt " + iso_utc(*summary.newest_attempt) + ")"
                                       : std::string("no refresh recorded"))
            << ": refreshing now\n";
    } else {
        next_refresh = *summary.newest_attempt + config.interval;
        health.last_refresh_at = summary.newest_attempt;
        catch_up = summary.never_attempted;
        log << "state is fresh (latest attempt " << iso_utc(*summary.newest_attempt)
            << "): publishing from it now, next refresh at " << iso_utc(next_refresh) << '\n';
    }
    health.next_refresh_at = next_refresh;
    std::chrono::seconds backoff = kInitialBackoff;

    while (!services.stop.stop_requested()) {
        bool cycle_ok = true;
        try {
            if (refresh_due || !catch_up.empty()) {
                if (!refresh_step(config, services, clock, state, refresh_due ? std::vector<std::string>{} : catch_up)) break;
                if (refresh_due) {
                    health.last_refresh_at = clock.now();
                    next_refresh = clock.now() + jittered(config.interval, services.random_unit());
                    health.next_refresh_at = next_refresh;
                    refresh_due = false;
                }
                catch_up.clear();
            }
            if (services.stop.stop_requested()) break;
            const ReleaseResult release =
                publish_release(state, services.signer, services.verifier, clock, config.public_dir, config.keep_releases);
            for (const auto& problem : release.publish.state_problems) log << "publish: warning: " << problem << '\n';
            const auto generated = parse_iso_utc(release.publish.manifest.generated_at);
            health.last_publish_at = generated;
            health.expires_at = generated ? std::optional<Seconds>(*generated + kArtifactTtl) : std::nullopt;
            health.published = true;
            log << "publish: release " << release.name << ", " << release.publish.manifest.profile_count
                << " profiles, expires " << (health.expires_at ? iso_utc(*health.expires_at) : "?") << ", "
                << release.pruned.size() << " old release(s) pruned\n";
            backoff = kInitialBackoff;
        } catch (const std::exception& error) {
            cycle_ok = false;
            health.published = false;
            log << "cycle failed: " << error.what() << "; retrying in " << format_duration(backoff) << '\n';
        }
        health.starting = false;
        write_health(config.public_dir, health, state, clock, log);

        Seconds wake = next_refresh;
        if (!cycle_ok) {
            // A refresh falling due inside the backoff happens when it is due.
            wake = clock.now() + backoff;
            if (!refresh_due && next_refresh < wake) wake = next_refresh;
            backoff = std::min(backoff * 2, kMaxBackoff);
        } else {
            log << "waiting until " << iso_utc(wake) << " (next refresh)\n";
        }
        // health.json is rewritten at least once per interval, so a wait longer than that is cut into parts.
        for (Seconds now = clock.now(); now < wake && !services.stop.stop_requested(); now = clock.now()) {
            (void)clock.wait_for(std::min<std::chrono::seconds>(wake - now, config.interval), services.stop);
            if (!services.stop.stop_requested() && clock.now() < wake) write_health(config.public_dir, health, state, clock, log);
        }
        if (clock.now() >= next_refresh) refresh_due = true;
    }
    log << "stopping\n";
    return 0;
}

}  // namespace vh::pricebot::daemon
