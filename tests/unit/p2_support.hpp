// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "goldens.hpp"
#include "pricebot/cli.hpp"
#include "pricebot/clock.hpp"
#include "pricebot/host/sandbox.hpp"
#include "pricebot/json.hpp"
#include "pricebot/sources.hpp"
#include "pricebot/stop.hpp"
#include "pricebot/transport.hpp"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

// Test doubles for refresh and publish (P2), as the reference's tests/support.py has them: a fake web serving the
// committed real-page fixtures at each provider's URL, a fixed clock, a temporary directory. No network, no sleeps.
namespace vh::pricebot::test {

inline std::filesystem::path fixtures_dir() { return PRICEBOT_FIXTURES_DIR; }
inline std::filesystem::path test_private_key() { return goldens_dir() / "keys" / "TEST-ONLY-ed25519.key"; }
inline std::filesystem::path test_public_key() { return goldens_dir() / "keys" / "TEST-ONLY-ed25519.pub"; }

// A directory removed with everything in it at the end of the test.
class TempDir {
public:
    TempDir() {
        std::string pattern = (std::filesystem::temp_directory_path() / "pricebot-test-XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) throw std::runtime_error("mkdtemp failed");
        path_ = pattern;
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() {
        std::error_code ec;
        std::filesystem::permissions(path_, std::filesystem::perms::owner_all, ec);
        std::filesystem::remove_all(path_, ec);
    }
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    [[nodiscard]] std::filesystem::path operator/(const std::string& rel) const { return path_ / rel; }

private:
    std::filesystem::path path_;
};

// A clock that reads what it is set to; sleeping and waiting move it forward instead of waiting. on_wait runs after
// each wait_for has moved the time (the daemon's waits), so a test can change the world or request a stop there.
class FakeClock final : public Clock {
public:
    explicit FakeClock(std::string_view iso = "2026-12-07T12:00:00Z") { set(iso); }
    void set(std::string_view iso) {
        const auto parsed = parse_iso_utc(iso);
        if (!parsed) throw std::invalid_argument("bad time");
        now_ = *parsed;
    }
    [[nodiscard]] Seconds now() const override { return now_; }
    void sleep_for(std::chrono::seconds duration) const override {
        now_ += duration;
        slept_.push_back(duration);
    }
    bool wait_for(std::chrono::seconds duration, const StopSignal& stop) const override {
        if (stop.stop_requested()) return true;
        now_ += duration;
        waited_.push_back(duration);
        if (on_wait) on_wait(waited_.size());
        return stop.stop_requested();
    }
    [[nodiscard]] const std::vector<std::chrono::seconds>& slept() const { return slept_; }
    [[nodiscard]] const std::vector<std::chrono::seconds>& waited() const { return waited_; }

    std::function<void(std::size_t wait_number)> on_wait;

private:
    mutable Seconds now_{};
    mutable std::vector<std::chrono::seconds> slept_;
    mutable std::vector<std::chrono::seconds> waited_;
};

// Serves each provider's real-page fixture at its live URL, and each AWS offer at its offer URL (the region's offer
// from the committed snapshot fixture, as tests/goldens/regenerate.py serves it to the reference). break_provider makes
// a page come back without its prices (a parse failure) or, for AWS, the offer host unreachable (a fetch failure, as
// the reference's FakeWeb raises httpx.ConnectError); restore undoes it. Bodies arrive in 1000-byte chunks.
class FakeWeb final : public Transport {
public:
    static constexpr std::string_view kBrokenPage = "<html><body><h1>Pricing</h1><p>Down for maintenance.</p></body></html>";

    FakeWeb() {
        for (const sources::Source& source : sources::all()) {
            if (source.kind == sources::Kind::page) {
                pages[std::string(source.url)] = read_file(fixtures_dir() / std::string(source.fixture_name));
            } else if (source.kind == sources::Kind::aws_offers) {
                const json::Value bundle = json::parse(read_file(fixtures_dir() / std::string(source.fixture_name)));
                const json::Value& regions = bundle.at("regions");
                for (auto region = regions.begin(); region != regions.end(); ++region)
                    for (auto offer = region.value().begin(); offer != region.value().end(); ++offer)
                        pages[sources::aws_offer_url(offer.key(), region.key())] = json::artifact_bytes(offer.value());
            }
        }
    }

    std::expected<FetchInfo, FetchFailure> get(std::string_view url, const FetchLimits& /*limits*/,
                                               const BodySink& sink) override {
        const std::string key(url);
        requests.push_back(key);
        if (const auto failure = failures.find(key); failure != failures.end()) {
            if (failure->second.remaining > 0) {
                --failure->second.remaining;
                return std::unexpected(failure->second.failure);
            }
        }
        if (broken_aws && key.starts_with("https://pricing.us-east-1.amazonaws.com/"))
            return std::unexpected(FetchFailure{FetchFailure::Kind::connect, "pricing.us-east-1.amazonaws.com unreachable", 0});
        const auto page = pages.find(key);
        if (page == pages.end()) return std::unexpected(FetchFailure{FetchFailure::Kind::connect, "no fixture for " + key, 0});
        const std::string body = broken.contains(key) ? std::string(kBrokenPage) : page->second;
        for (std::size_t at = 0; at < body.size(); at += 1000) {
            if (on_chunk) on_chunk(key, at / 1000);
            if (!sink(std::string_view(body).substr(at, 1000)))
                return std::unexpected(FetchFailure{FetchFailure::Kind::aborted, "receiver stopped", 0});
        }
        return FetchInfo{200, "text/html", key, body.size()};
    }

    void break_provider(std::string_view provider) {
        const sources::Source* source = sources::find(provider);
        if (source->kind == sources::Kind::aws_offers)
            broken_aws = true;
        else
            broken.insert(std::string(source->url));
    }
    void restore(std::string_view provider) {
        const sources::Source* source = sources::find(provider);
        if (source->kind == sources::Kind::aws_offers)
            broken_aws = false;
        else
            broken.erase(std::string(source->url));
    }
    // The next `times` requests of `url` fail with `failure`.
    void fail(const std::string& url, FetchFailure failure, int times) { failures[url] = {std::move(failure), times}; }

    std::map<std::string, std::string> pages;
    std::set<std::string> broken;
    bool broken_aws{false};
    std::vector<std::string> requests;
    // Called before each chunk is handed over (url, chunk number from 0): a test can request a stop mid-download.
    std::function<void(const std::string& url, std::size_t chunk)> on_chunk;

private:
    struct Planned {
        FetchFailure failure;
        int remaining;
    };
    std::map<std::string, Planned> failures;
};

// A Transport that hands out a shared FakeWeb (the CLI owns the transport it creates).
class SharedWeb final : public Transport {
public:
    explicit SharedWeb(FakeWeb& web) : web_(web) {}
    std::expected<FetchInfo, FetchFailure> get(std::string_view url, const FetchLimits& limits, const BodySink& sink) override {
        return web_.get(url, limits, sink);
    }

private:
    FakeWeb& web_;
};

struct CliResult {
    int code;
    std::string out;
    std::string err;
};

// What the fake confinement reports by default: everything in force, as on a current kernel.
inline host::sandbox::Report confined_report() {
    return {.landlock_abi = 4, .filesystem = true, .network = true, .seccomp = true, .detail = ""};
}

// The command line, in process, against a temporary state directory, the TEST key, the fake web and the fake clock.
// Confinement is a fake: it records each policy and returns `confinement` (the real one is tested in test_sandbox.cpp,
// in a child process).
class Bot {
public:
    explicit Bot(const TempDir& dir) : dir_(dir) {
        environment = {
            {"PRICE_BOT_STATE_DIR", (dir / "state").string()},
            {"PRICE_BOT_PUBLIC_DIR", (dir / "public").string()},
            {"PRICE_BOT_SIGNING_PRIVATE_KEY_PATH", test_private_key().string()},
            {"PRICE_BOT_SIGNING_PUBLIC_KEY_PATH", test_public_key().string()},
            {"PRICE_BOT_LIVE", "0"},
        };
        std::filesystem::create_directories(dir / "scratch");
    }

    CliResult run(const std::vector<std::string>& args) {
        std::ostringstream out;
        std::ostringstream err;
        const cli::Services services{
            .transport = [this] { return std::make_unique<SharedWeb>(web); },
            .clock = &clock,
            .scratch_dir = dir_ / "scratch",
            .stop = &stop,
            .random_unit = [this] { return random_unit; },
            .confine = confine(),
        };
        const int code = cli::run(args, environment, out, err, services);
        return {code, out.str(), err.str()};
    }

    // The fake confinement, for a test that builds its own cli::Services.
    std::function<host::sandbox::Report(const host::sandbox::Policy&)> confine() {
        return [this](const host::sandbox::Policy& policy) {
            policies.push_back(policy);
            return confinement;
        };
    }

    FakeWeb web;
    FakeClock clock;
    StopSignal stop;
    double random_unit{0.5};  // the jitter's draw: 0.5 is no jitter at all
    cli::Environment environment;
    host::sandbox::Report confinement{confined_report()};
    std::vector<host::sandbox::Policy> policies;  // every policy a command confined itself to, in order

private:
    const TempDir& dir_;
};

inline void write_file(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) throw std::runtime_error("cannot write " + path.string());
}

// Every regular file under `root`, by relative path, with its bytes.
inline std::map<std::string, std::string> tree(const std::filesystem::path& root) {
    std::map<std::string, std::string> out;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
        if (entry.is_regular_file()) out[std::filesystem::relative(entry.path(), root).generic_string()] = read_file(entry.path());
    return out;
}

}  // namespace vh::pricebot::test
