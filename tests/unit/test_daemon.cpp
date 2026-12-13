// Copyright (c) 2026 Valkyrian Labs LLC
//
// The hosted daemon (P3): the run loop, releases by directory swap, health.json, the instance lock, and the CLI around
// them. The loop runs in process against the fake web and a fake clock whose waits move time forward and call back
// into the test, so a day of daemon life takes milliseconds: no sleeps, no threads, no child processes.
#include "p2_support.hpp"
#include "pricebot/daemon.hpp"
#include "pricebot/host/openssl_signing.hpp"
#include "pricebot/models.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/publish.hpp"
#include "pricebot/refresh.hpp"
#include "pricebot/state.hpp"
#include "pricebot/version.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <random>
#include <sys/stat.h>

namespace vh::pricebot {
namespace {

using namespace std::chrono_literals;
using test::Bot;
using test::TempDir;

constexpr std::string_view kT0 = "2026-12-07T12:00:00Z";

Seconds at(std::string_view iso) { return *parse_iso_utc(iso); }

bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

std::vector<std::string> live_providers() {
    std::vector<std::string> out;
    for (const sources::Source& source : sources::all())
        if (source.kind != sources::Kind::manual) out.emplace_back(source.provider);
    return out;
}

json::Value read_health(const TempDir& dir) { return json::parse(test::read_file(dir / "public/health.json")); }

std::size_t count_requests(const Bot& bot, std::string_view url) {
    return static_cast<std::size_t>(std::count(bot.web.requests.begin(), bot.web.requests.end(), std::string(url)));
}

constexpr std::string_view kStorjUrl = "https://storj.dev/dcs/pricing/simplified";

std::vector<std::string> release_names(const TempDir& dir) {
    std::vector<std::string> out;
    for (const auto& entry : std::filesystem::directory_iterator(dir / "public/releases"))
        out.push_back(entry.path().filename().string());
    std::sort(out.begin(), out.end());
    return out;
}

// Calls `action(n)` on the daemon's n-th wait of an hour or more (its waits between cycles), not on the fetch retries'
// second-long sleeps, which also go through wait_for once the daemon makes them interruptible.
void on_long_wait(Bot& bot, std::function<void(int)> action) {
    auto count = std::make_shared<int>(0);
    bot.clock.on_wait = [&bot, count, action = std::move(action)](std::size_t) {
        if (bot.clock.waited().back() >= 1h) action(++*count);
    };
}

// Runs the daemon until its first wait between cycles.
test::CliResult run_one_cycle(Bot& bot) {
    on_long_wait(bot, [&bot](int) { bot.stop.request_stop(); });
    return bot.run({"run"});
}

// ╭──────────────────────────────── SETTINGS ────────────────────────────────╮

TEST(DaemonInterval, ParsesSecondsAndUnits) {
    EXPECT_EQ(daemon::parse_interval("86400"), 86400s);
    EXPECT_EQ(daemon::parse_interval("45s"), 45s);
    EXPECT_EQ(daemon::parse_interval("90m"), 90min);
    EXPECT_EQ(daemon::parse_interval("24h"), 24h);
    EXPECT_EQ(daemon::parse_interval("2d"), 48h);
    EXPECT_EQ(daemon::parse_interval("999999999999"), 999999999999s);
}

TEST(DaemonInterval, RejectsEverythingElse) {
    for (const std::string_view text : {"", "0", "0h", "-5", "+5", "1.5h", "24x", "h", "24 h", " 24h", "24h ", "24hh",
                                        "1e3", "9999999999999", "24H"})
        EXPECT_FALSE(daemon::parse_interval(text)) << '"' << text << '"';
}

TEST(DaemonJitter, StaysWithinTenPercentOfTheInterval) {
    EXPECT_EQ(daemon::jittered(24h, 0.0), 77760s);
    EXPECT_EQ(daemon::jittered(24h, 0.5), 86400s);
    EXPECT_EQ(daemon::jittered(24h, 1.0), 95040s);
    EXPECT_EQ(daemon::jittered(24h, -3.0), 77760s);
    EXPECT_EQ(daemon::jittered(24h, 7.0), 95040s);
    EXPECT_EQ(daemon::jittered(24h, std::nan("")), 86400s);
    std::mt19937_64 engine{547};
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    std::set<long long> seen;
    for (int i = 0; i < 1000; ++i) {
        const auto wait = daemon::jittered(24h, uniform(engine));
        ASSERT_GE(wait, 77760s);
        ASSERT_LE(wait, 95040s);
        seen.insert(wait.count());
    }
    EXPECT_GT(seen.size(), 900u);  // spread out, never one fixed second
}

// ╭────────────────────────────────── LOOP ──────────────────────────────────╮

TEST(DaemonRun, FirstStartWithoutStateRefreshesPublishesAndWaitsTheInterval) {
    TempDir dir;
    Bot bot(dir);
    const auto result = run_one_cycle(bot);
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(contains(result.err, "no refresh recorded: refreshing now")) << result.err;
    EXPECT_TRUE(contains(result.err, "stopping")) << result.err;
    EXPECT_EQ(count_requests(bot, kStorjUrl), 1u);
    EXPECT_EQ(bot.clock.waited(), std::vector<std::chrono::seconds>{24h});

    EXPECT_EQ(daemon::current_release(dir / "public"), "20261207T120000Z");
    EXPECT_EQ(std::filesystem::read_symlink(dir / "public/current"), std::filesystem::path("releases/20261207T120000Z"));
    const auto validated = bot.run({"validate", (dir / "public/current").string()});
    EXPECT_EQ(validated.code, 0) << validated.err;
    EXPECT_TRUE(std::filesystem::exists(dir / "public/current/public-key.pem"));

    const json::Value health = read_health(dir);
    EXPECT_EQ(health.at("format"), "vaulthalla.price-bot.health.v1");
    EXPECT_EQ(health.at("status"), "ok");
    EXPECT_EQ(health.at("version"), std::string(version()));
    EXPECT_EQ(health.at("started_at"), kT0);
    EXPECT_EQ(health.at("last_refresh_at"), kT0);
    EXPECT_EQ(health.at("last_publish_at"), kT0);
    EXPECT_EQ(health.at("expires_at"), "2026-12-10T12:00:00Z");
    EXPECT_EQ(health.at("next_refresh_at"), "2026-12-08T12:00:00Z");
    for (const sources::Source& source : sources::all()) {
        const json::Value& provider = health.at("providers").at(std::string(source.provider));
        if (source.kind == sources::Kind::manual) {
            EXPECT_EQ(provider.at("status"), "manual");
        } else {
            EXPECT_EQ(provider.at("status"), "ok") << source.provider;
            EXPECT_EQ(provider.at("retrieved_at"), kT0);
            EXPECT_TRUE(provider.at("failing_since").is_null());
        }
    }
}

TEST(DaemonRun, TheJitterSetsTheWait) {
    TempDir dir;
    Bot bot(dir);
    bot.random_unit = 0.0;
    ASSERT_EQ(run_one_cycle(bot).code, 0);
    EXPECT_EQ(bot.clock.waited(), std::vector<std::chrono::seconds>{77760s});
    EXPECT_EQ(read_health(dir).at("next_refresh_at"), iso_utc(at(kT0) + 77760s));
}

TEST(DaemonRun, RestartWithFreshStatePublishesAtOnceWithoutFetching) {
    TempDir dir;
    {
        Bot first(dir);
        ASSERT_EQ(run_one_cycle(first).code, 0);
    }
    Bot second(dir);
    second.clock.set("2026-12-07T13:00:00Z");
    const auto result = run_one_cycle(second);
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(contains(result.err, "state is fresh")) << result.err;
    EXPECT_TRUE(second.web.requests.empty());
    EXPECT_EQ(second.clock.waited(), std::vector<std::chrono::seconds>{23h});  // the remainder
    EXPECT_EQ(daemon::current_release(dir / "public"), "20261207T130000Z");
    EXPECT_EQ(release_names(dir), (std::vector<std::string>{"20261207T120000Z", "20261207T130000Z"}));
    const json::Value health = read_health(dir);
    EXPECT_EQ(health.at("status"), "ok");
    EXPECT_EQ(health.at("started_at"), "2026-12-07T13:00:00Z");
    EXPECT_EQ(health.at("last_refresh_at"), kT0);
    EXPECT_EQ(health.at("last_publish_at"), "2026-12-07T13:00:00Z");
    EXPECT_EQ(health.at("expires_at"), "2026-12-10T13:00:00Z");
    EXPECT_EQ(health.at("next_refresh_at"), "2026-12-08T12:00:00Z");
}

TEST(DaemonRun, RestartWithStaleStateRefreshesAtOnce) {
    TempDir dir;
    {
        Bot first(dir);
        ASSERT_EQ(run_one_cycle(first).code, 0);
    }
    Bot second(dir);
    second.clock.set("2026-12-08T12:00:00Z");  // exactly one interval later
    const auto result = run_one_cycle(second);
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(contains(result.err, "state is older than the interval")) << result.err;
    EXPECT_EQ(count_requests(second, kStorjUrl), 1u);
    EXPECT_EQ(read_health(dir).at("last_refresh_at"), "2026-12-08T12:00:00Z");
}

TEST(DaemonRun, RestartRefreshesAtOnceOnlyAProviderNeverAttempted) {
    TempDir dir;
    {
        Bot first(dir);
        ASSERT_EQ(run_one_cycle(first).code, 0);
    }
    // As if a new version had added Storj: fresh state for everything else.
    std::filesystem::remove(dir / "state/storj.json");
    Bot second(dir);
    second.clock.set("2026-12-07T13:00:00Z");
    const auto result = run_one_cycle(second);
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_EQ(second.web.requests, std::vector<std::string>{std::string(kStorjUrl)});
    EXPECT_EQ(second.clock.waited(), std::vector<std::chrono::seconds>{23h});
    EXPECT_EQ(read_health(dir).at("status"), "ok");
}

TEST(DaemonRun, EveryFetchFailingStillPublishesWithAFreshExpiry) {
    TempDir dir;
    Bot bot(dir);
    on_long_wait(bot, [&](int n) {
        if (n == 1)
            for (const auto& provider : live_providers()) bot.web.break_provider(provider);
        else
            bot.stop.request_stop();
    });
    const auto result = bot.run({"run"});
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(contains(result.err, "refresh: storj: failed, keeping its latest successful profiles")) << result.err;

    const std::string t1 = "2026-12-08T12:00:00Z";
    // The fetch retries' sleeps (AWS is unreachable, which is transient) moved the clock on during the second refresh.
    const json::Value health = read_health(dir);
    EXPECT_EQ(health.at("status"), "degraded");
    const auto published = at(health.at("last_publish_at").get<std::string>());
    EXPECT_GE(published, at(t1));
    EXPECT_LT(published, at(t1) + 1min);
    EXPECT_EQ(health.at("expires_at"), iso_utc(published + kArtifactTtl));
    for (const auto& provider : live_providers()) {
        const json::Value& entry = health.at("providers").at(provider);
        EXPECT_EQ(entry.at("status"), "failing") << provider;
        EXPECT_EQ(entry.at("retrieved_at"), kT0) << provider;
        EXPECT_FALSE(entry.at("failing_since").is_null()) << provider;
    }

    // The published fallback: the latest successful profiles, marked failed, with the new expiry; and it validates.
    const auto current = dir / "public/current";
    EXPECT_EQ(bot.run({"validate", current.string()}).code, 0);
    const Manifest manifest = parse_manifest(test::read_file(current / "manifest.json"));
    EXPECT_EQ(manifest.generated_at, iso_utc(published));
    for (const auto& ref : manifest.profiles) {
        EXPECT_EQ(ref.expires_at, iso_utc(published + kArtifactTtl));
        const RatingProfile profile = parse_rating_profile(test::read_file(current / ref.href));
        if (profile.provenance.source_mode == SourceMode::live) {
            ASSERT_TRUE(profile.provenance.latest_attempt) << ref.profile_id;
            EXPECT_EQ(profile.provenance.latest_attempt->status, AttemptStatus::failed) << ref.profile_id;
            EXPECT_EQ(profile.provenance.retrieved_at, std::string(kT0));
        }
    }
}

TEST(DaemonRun, AStopRequestedBeforeStartDoesNothing) {
    TempDir dir;
    Bot bot(dir);
    bot.stop.request_stop();
    const auto result = bot.run({"run"});
    EXPECT_EQ(result.code, 0);
    EXPECT_TRUE(bot.web.requests.empty());
    EXPECT_FALSE(std::filesystem::exists(dir / "public/current"));
    EXPECT_TRUE(bot.clock.waited().empty());
}

TEST(DaemonRun, AStopDuringTheWaitEndsItAtOnce) {
    TempDir dir;
    Bot bot(dir);
    bot.clock.on_wait = [&](std::size_t) { bot.stop.request_stop(); };
    ASSERT_EQ(bot.run({"run"}).code, 0);
    EXPECT_EQ(bot.clock.waited().size(), 1u);
    EXPECT_EQ(count_requests(bot, kStorjUrl), 1u);  // one refresh, never a second
}

TEST(DaemonRun, AStopDuringARefreshPublishesNothingAndRecordsNoFailure) {
    TempDir dir;
    Bot bot(dir);
    // AWS is unreachable (transient), so its retry sleeps are waits: the first one is the stop.
    bot.web.break_provider("aws-s3");
    bot.clock.on_wait = [&](std::size_t) { bot.stop.request_stop(); };
    const auto result = bot.run({"run"});
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(contains(result.err, "refresh: stopped before every provider was done")) << result.err;
    EXPECT_FALSE(std::filesystem::exists(dir / "public/current"));
    EXPECT_FALSE(std::filesystem::exists(dir / "state/aws-s3.json"));  // the shutdown is not the source's failure
    EXPECT_EQ(count_requests(bot, kStorjUrl), 0u);                     // the providers after it were not attempted
}

TEST(DaemonRun, ACycleThatThrowsIsRetriedAfterABackoffWithoutRefetching) {
    TempDir dir;
    Bot bot(dir);
    std::filesystem::create_directories(dir / "public");
    test::write_file(dir / "public/releases", "not a directory");
    json::Value health_after_failure;
    bot.clock.on_wait = [&](std::size_t n) {
        if (n == 1) {
            health_after_failure = read_health(dir);
            std::filesystem::remove(dir / "public/releases");
        } else {
            bot.stop.request_stop();
        }
    };
    const auto result = bot.run({"run"});
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(contains(result.err, "cycle failed: ")) << result.err;
    EXPECT_TRUE(contains(result.err, "retrying in 1m")) << result.err;
    EXPECT_EQ(bot.clock.waited(), (std::vector<std::chrono::seconds>{60s, 24h - 60s}));
    EXPECT_EQ(count_requests(bot, kStorjUrl), 1u);

    EXPECT_EQ(health_after_failure.at("status"), "failing");
    EXPECT_TRUE(health_after_failure.at("last_publish_at").is_null());
    EXPECT_EQ(health_after_failure.at("last_refresh_at"), kT0);
    const json::Value health = read_health(dir);
    EXPECT_EQ(health.at("status"), "ok");
    EXPECT_EQ(health.at("last_publish_at"), "2026-12-07T12:01:00Z");
}

TEST(DaemonRun, TheBackoffDoublesUpToAnHour) {
    TempDir dir;
    Bot bot(dir);
    std::filesystem::create_directories(dir / "public");
    test::write_file(dir / "public/releases", "not a directory");
    bot.clock.on_wait = [&](std::size_t n) {
        if (n == 9) bot.stop.request_stop();
    };
    ASSERT_EQ(bot.run({"run"}).code, 0);
    EXPECT_EQ(bot.clock.waited(), (std::vector<std::chrono::seconds>{1min, 2min, 4min, 8min, 16min, 32min, 60min, 60min, 60min}));
    EXPECT_EQ(count_requests(bot, kStorjUrl), 1u);  // retried publishing, never re-scraped
    EXPECT_EQ(read_health(dir).at("status"), "failing");
}

TEST(DaemonRun, ARefreshFallingDueDuringTheBackoffHappensOnTime) {
    TempDir dir;
    Bot bot(dir);
    bot.environment["PRICE_BOT_REFRESH_INTERVAL"] = "15m";
    std::filesystem::create_directories(dir / "public");
    test::write_file(dir / "public/releases", "not a directory");
    bot.clock.on_wait = [&](std::size_t n) {
        if (n == 5) bot.stop.request_stop();
    };
    ASSERT_EQ(bot.run({"run"}).code, 0);
    // 1 + 2 + 4 + 8 minutes of backoff end exactly at the 15-minute refresh; after it the 16-minute backoff is cut to the
    // next refresh, 15 minutes later.
    EXPECT_EQ(bot.clock.waited(), (std::vector<std::chrono::seconds>{1min, 2min, 4min, 8min, 15min}));
    EXPECT_EQ(count_requests(bot, kStorjUrl), 2u);
}

TEST(DaemonRun, ReadsItsIntervalFromTheEnvironment) {
    TempDir dir;
    Bot bot(dir);
    bot.environment["PRICE_BOT_REFRESH_INTERVAL"] = "90m";
    ASSERT_EQ(run_one_cycle(bot).code, 0);
    EXPECT_EQ(bot.clock.waited(), std::vector<std::chrono::seconds>{90min});
}

TEST(DaemonRun, RefusesAnIntervalOutsideItsRange) {
    for (const std::string_view value : {"10m", "49h", "soon", "0"}) {
        TempDir dir;
        Bot bot(dir);
        bot.environment["PRICE_BOT_REFRESH_INTERVAL"] = std::string(value);
        const auto result = bot.run({"run"});
        EXPECT_EQ(result.code, 78) << value;  // a configuration error: restarting will not help
        EXPECT_TRUE(contains(result.err, "PRICE_BOT_REFRESH_INTERVAL")) << result.err;
        EXPECT_TRUE(bot.web.requests.empty());
    }
}

TEST(DaemonRun, NeedsTheSigningKey) {
    TempDir dir;
    Bot bot(dir);
    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_PATH"] = (dir / "missing.key").string();
    const auto result = bot.run({"run"});
    EXPECT_EQ(result.code, 78);
    EXPECT_TRUE(contains(result.err, "no signing key")) << result.err;
    EXPECT_TRUE(bot.web.requests.empty());
}

// ╭──────────────────────────────── RELEASES ────────────────────────────────╮

class Releases : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0); }

    daemon::ReleaseResult publish(std::size_t keep = daemon::kKeptReleases) {
        return daemon::publish_release(state, signer, verifier, bot.clock, dir / "public", keep);
    }

    TempDir dir;
    Bot bot{dir};
    FileStateStore state{dir / "state"};
    host::OpenSslSigner signer = host::OpenSslSigner::from_file(test::test_private_key());
    host::OpenSslVerifier verifier = host::OpenSslVerifier::from_file(test::test_public_key());
};

TEST_F(Releases, OnlyThePublisherCanAuthorizeEachGenerationsNewProfileKey) {
    const auto first = publish();
    const auto second = publish();
    const auto& a = first.publish.manifest.profile_signing_key;
    const auto& b = second.publish.manifest.profile_signing_key;
    ASSERT_TRUE(a);
    ASSERT_TRUE(b);
    EXPECT_NE(*a, *b);
    EXPECT_NE(*b, signer.public_key_pem());
    const auto dir2 = dir / "public/current";
    EXPECT_NO_THROW((void)validate(dir2, verifier));
    EXPECT_THROW((void)validate(dir2, host::OpenSslVerifier::from_pem(*b)), ValidationError);
    const auto sig = second.publish.manifest.profiles.front().signature;
    std::filesystem::copy_file(dir / "public/releases" / first.name / sig, dir2 / sig,
                               std::filesystem::copy_options::overwrite_existing);
    EXPECT_THROW((void)validate(dir2, verifier), ValidationError);
}

TEST_F(Releases, KeepTheNewestThreeAndServeTheNewest) {
    std::vector<std::size_t> pruned;
    for (int i = 0; i < 5; ++i) {
        pruned.push_back(publish().pruned.size());
        bot.clock.sleep_for(1s);
    }
    EXPECT_EQ(pruned, (std::vector<std::size_t>{0, 0, 0, 1, 1}));
    EXPECT_EQ(release_names(dir),
              (std::vector<std::string>{"20261207T120002Z", "20261207T120003Z", "20261207T120004Z"}));
    EXPECT_EQ(daemon::current_release(dir / "public"), "20261207T120004Z");
    EXPECT_NO_THROW((void)validate(dir / "public/current", verifier));
    // Nothing else is left beside them: no temporary symlink.
    std::set<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(dir / "public")) names.insert(entry.path().filename().string());
    EXPECT_EQ(names, (std::set<std::string>{"current", "releases"}));
}

TEST_F(Releases, TwoInTheSameSecondGetDistinctNames) {
    EXPECT_EQ(publish().name, "20261207T120000Z");
    EXPECT_EQ(publish().name, "20261207T120000Z-1");
    EXPECT_EQ(publish().name, "20261207T120000Z-2");
    EXPECT_EQ(daemon::current_release(dir / "public"), "20261207T120000Z-2");
}

TEST_F(Releases, AReleaseThatDoesNotValidateIsRemovedAndNeverServed) {
    (void)publish();
    bot.clock.sleep_for(1s);
    const host::OpenSslVerifier other = host::OpenSslVerifier::from_pem(host::generate_key_pair().public_key);
    EXPECT_THROW((void)daemon::publish_release(state, signer, other, bot.clock, dir / "public"), ValidationError);
    EXPECT_EQ(release_names(dir), std::vector<std::string>{"20261207T120000Z"});
    EXPECT_EQ(daemon::current_release(dir / "public"), "20261207T120000Z");
}

TEST_F(Releases, AnEmptyStateFailsWithoutTouchingWhatIsServed) {
    (void)publish();
    bot.clock.sleep_for(1s);
    TempDir empty;
    const FileStateStore none(empty / "state");
    EXPECT_THROW((void)daemon::publish_release(none, signer, verifier, bot.clock, dir / "public"), PublishError);
    EXPECT_EQ(release_names(dir), std::vector<std::string>{"20261207T120000Z"});
    EXPECT_EQ(daemon::current_release(dir / "public"), "20261207T120000Z");
}

TEST_F(Releases, ALeftoverTemporarySymlinkIsCleanedUp) {
    std::filesystem::create_directories(dir / "public");
    std::filesystem::create_symlink("releases/gone", dir / "public/.current.tmp-0123456789abcdef");
    (void)publish();
    EXPECT_FALSE(std::filesystem::is_symlink(dir / "public/.current.tmp-0123456789abcdef"));
}

TEST_F(Releases, TheReleaseBeingServedIsNeverPruned) {
    // A release named later than the one being served (a clock that stepped back) cannot push it out.
    std::filesystem::create_directories(dir / "public/releases/29990101T000000Z");
    std::filesystem::create_directories(dir / "public/releases/29990102T000000Z");
    const auto result = publish(2);
    EXPECT_EQ(release_names(dir), (std::vector<std::string>{"20261207T120000Z", "29990101T000000Z", "29990102T000000Z"}));
    EXPECT_TRUE(result.pruned.empty());
    EXPECT_EQ(daemon::current_release(dir / "public"), "20261207T120000Z");
}

TEST(ReleaseCurrent, IsNothingWithoutASymlink) {
    TempDir dir;
    EXPECT_FALSE(daemon::current_release(dir.path()));
    std::filesystem::create_directories(dir / "current");
    EXPECT_FALSE(daemon::current_release(dir.path()));
}

TEST(ReleaseCli, PublishReleaseServesANewReleaseAndRefusesOut) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    const auto result = bot.run({"publish", "--release"});
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(contains(result.out, "as release 20261207T120000Z")) << result.out;
    EXPECT_EQ(daemon::current_release(dir / "public"), "20261207T120000Z");
    EXPECT_EQ(bot.run({"validate", (dir / "public/current").string()}).code, 0);
    EXPECT_EQ(bot.run({"publish", "--release", "--out", (dir / "x").string()}).code, 2);
}

// ╭───────────────────────────────── HEALTH ─────────────────────────────────╮

class Health : public ::testing::Test {
protected:
    daemon::HealthInputs inputs() const {
        return {.version = "9.9.9", .commit = "", .started_at = at(kT0), .last_refresh_at = at(kT0),
                .last_publish_at = at(kT0), .expires_at = at(kT0) + kArtifactTtl, .next_refresh_at = at(kT0) + 24h,
                .published = true};
    }

    TempDir dir;
    Bot bot{dir};
    FileStateStore state{dir / "state"};
};

TEST_F(Health, OkWhenEveryLiveProviderSucceeded) {
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    const json::Value document = daemon::health_document(inputs(), state);
    EXPECT_EQ(daemon::health_status(document), daemon::Status::ok);
    std::set<std::string> keys;
    for (auto it = document.begin(); it != document.end(); ++it) keys.insert(it.key());
    EXPECT_EQ(keys, (std::set<std::string>{"commit", "contract", "expires_at", "format", "last_publish_at", "last_refresh_at",
                                           "next_refresh_at", "pid", "providers", "sandbox", "service", "started_at",
                                           "status", "updated_at", "version"}));
    EXPECT_EQ(document.at("contract"), 1);
    EXPECT_TRUE(document.at("commit").is_null());
    EXPECT_EQ(document.at("version"), "9.9.9");
    EXPECT_EQ(document.at("next_refresh_at"), "2026-12-08T12:00:00Z");
    EXPECT_EQ(document.at("providers").size(), sources::all().size());
    for (const auto& [name, entry] : document.at("providers").items()) {
        std::set<std::string> entry_keys;
        for (auto it = entry.begin(); it != entry.end(); ++it) entry_keys.insert(it.key());
        EXPECT_EQ(entry_keys, (std::set<std::string>{"failing_since", "retrieved_at", "status"})) << name;
    }
    auto with_commit = inputs();
    with_commit.commit = "0123abcd";
    EXPECT_EQ(daemon::health_document(with_commit, state).at("commit"), "0123abcd");
}

TEST_F(Health, DegradedWhileAProviderFailsWithoutItsErrorText) {
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    bot.clock.set("2026-12-08T12:00:00Z");
    bot.web.break_provider("wasabi");
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 1);
    const json::Value document = daemon::health_document(inputs(), state);
    EXPECT_EQ(daemon::health_status(document), daemon::Status::degraded);
    const json::Value& wasabi = document.at("providers").at("wasabi");
    EXPECT_EQ(wasabi.at("status"), "failing");
    EXPECT_EQ(wasabi.at("failing_since"), "2026-12-08T12:00:00Z");
    EXPECT_EQ(wasabi.at("retrieved_at"), kT0);
    EXPECT_EQ(document.at("providers").at("storj").at("status"), "ok");
    EXPECT_EQ(document.at("providers").at("storj").at("retrieved_at"), "2026-12-08T12:00:00Z");
    // The recorded error ("ValueError: ...") and the host's paths stay out of the public document.
    const std::string bytes = json::dump(document);
    EXPECT_FALSE(contains(bytes, "Error")) << bytes;
    EXPECT_FALSE(contains(bytes, dir.path().string())) << bytes;
}

TEST_F(Health, FailingWhenNothingCouldBePublished) {
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    auto failed = inputs();
    failed.published = false;
    EXPECT_EQ(daemon::health_status(daemon::health_document(failed, state)), daemon::Status::failing);
}

TEST_F(Health, ProvidersNeverFetchedAreNotOk) {
    const json::Value document = daemon::health_document(inputs(), state);
    EXPECT_EQ(daemon::health_status(document), daemon::Status::degraded);
    EXPECT_EQ(document.at("providers").at("aws-s3").at("status"), "never_fetched");
    EXPECT_TRUE(document.at("providers").at("aws-s3").at("retrieved_at").is_null());
    EXPECT_EQ(document.at("providers").at("ceph").at("status"), "manual");
}

// ╭─────────────────────────────── SINGLE INSTANCE ──────────────────────────────╮

TEST(InstanceLock, ASecondHolderFailsAtOnce) {
    TempDir dir;
    {
        const daemon::InstanceLock first(dir / "state");
        EXPECT_THROW(daemon::InstanceLock second(dir / "state"), daemon::LockHeld);
        struct stat info {};
        ASSERT_EQ(::stat((dir / "state").c_str(), &info), 0);
        EXPECT_EQ(static_cast<unsigned>(info.st_mode & 0777), 0700u);
    }
    EXPECT_NO_THROW(daemon::InstanceLock again(dir / "state"));
}

TEST(InstanceLock, RefreshPublishAndRunRefuseWhileItIsHeld) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live", "--provider", "storj"}).code, 0);
    bot.web.requests.clear();
    const daemon::InstanceLock held(dir / "state");
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"refresh", "--live"}, {"publish", "--out", (dir / "out").string()}, {"publish", "--release"},
          {"run"}}) {
        const auto result = bot.run(args);
        EXPECT_EQ(result.code, args[0] == "run" ? 75 : 1) << args[0];  // run: "held, do not restart at once"
        EXPECT_TRUE(contains(result.err, "another vaulthalla-price-bot process holds")) << result.err;
    }
    EXPECT_TRUE(bot.web.requests.empty());
    EXPECT_FALSE(std::filesystem::exists(dir / "out"));
    EXPECT_FALSE(std::filesystem::exists(dir / "public"));
    // Reading commands do not take it.
    EXPECT_EQ(bot.run({"check-sources", "--fixture-dir", test::fixtures_dir().string(), "--provider", "storj"}).code, 0);
}

// ╭───────────────────────────── REFRESH STOPPING ─────────────────────────────╮

TEST(RefreshStop, ProvidersAfterTheStopAreNotAttempted) {
    TempDir dir;
    test::FakeWeb web;
    test::FakeClock clock;
    const parse::InProcessParser parser;
    FileStateStore state(dir / "state");
    int asked = 0;
    // Asked before each provider: go for the first, stop after.
    const RefreshReport report = refresh({web, parser, state, clock, dir.path()}, {std::nullopt, [&] { return ++asked > 1; }});
    ASSERT_EQ(report.providers.size(), sources::all().size());
    EXPECT_EQ(report.providers[0].outcome, RefreshOutcome::stored);
    for (std::size_t i = 1; i < report.providers.size(); ++i) {
        EXPECT_EQ(report.providers[i].outcome, RefreshOutcome::stopped) << report.providers[i].provider;
        EXPECT_FALSE(std::filesystem::exists(state.path_for(report.providers[i].provider)));
    }
    EXPECT_TRUE(report.failed().empty());
}

TEST(RefreshStop, AFailureDuringAStopIsNotRecorded) {
    TempDir dir;
    test::FakeWeb web;
    web.break_provider("storj");
    test::FakeClock clock;
    const parse::InProcessParser parser;
    FileStateStore state(dir / "state");
    int asked = 0;
    // Before the provider: go; after its failure: stopping.
    const RefreshReport report = refresh({web, parser, state, clock, dir.path()}, {"storj", [&] { return ++asked > 1; }});
    ASSERT_EQ(report.providers.size(), 1u);
    EXPECT_EQ(report.providers[0].outcome, RefreshOutcome::stopped);
    EXPECT_TRUE(report.providers[0].error.empty());
    EXPECT_FALSE(std::filesystem::exists(state.path_for("storj")));
}

// ╭──────────────────────────────── CLI ODDS ────────────────────────────────╮

TEST(DaemonCli, AwsDownloadsGoUnderTheStateDirectoryOrTmpdir) {
    for (const bool with_tmpdir : {false, true}) {
        TempDir dir;
        Bot bot(dir);
        if (with_tmpdir) bot.environment["TMPDIR"] = (dir / "tmp").string();
        std::ostringstream out, err;
        const cli::Services services{
            .transport = [&] { return std::make_unique<test::SharedWeb>(bot.web); },
            .clock = &bot.clock,
            .scratch_dir = {},
            .confine = bot.confine(),
        };
        ASSERT_EQ(cli::run({"refresh", "--live", "--provider", "aws-s3"}, bot.environment, out, err, services), 0) << err.str();
        EXPECT_EQ(std::filesystem::is_directory(dir / "tmp"), with_tmpdir);
        EXPECT_EQ(std::filesystem::is_directory(dir / "state/scratch"), !with_tmpdir);
        // The downloads themselves are removed.
        const auto scratch = with_tmpdir ? dir / "tmp" : dir / "state/scratch";
        EXPECT_TRUE(std::filesystem::is_empty(scratch));
    }
}

TEST(DaemonCli, VersionNamesTheCommitWhenTheBuildKnowsIt) {
    TempDir dir;
    Bot bot(dir);
    const auto result = bot.run({"--version"});
    EXPECT_EQ(result.code, 0);
    const std::string expected = "vaulthalla-price-bot " + std::string(version()) +
                                 (commit().empty() ? std::string() : " (commit " + std::string(commit()) + ")") + "\n";
    EXPECT_EQ(result.out, expected);
}

TEST(StopSignal, WaitsUntilTheTimeoutOrTheStop) {
    const StopSignal stop;
    EXPECT_FALSE(stop.stop_requested());
    EXPECT_FALSE(stop.wait_for(0ms));
    stop.request_stop();
    EXPECT_TRUE(stop.wait_for(24h));  // returns at once once requested
    EXPECT_TRUE(stop.stop_requested());
}

}  // namespace
}  // namespace vh::pricebot
