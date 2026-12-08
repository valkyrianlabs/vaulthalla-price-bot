// Copyright (c) 2026 Valkyrian Labs LLC
//
// What a refresh stores and a publish ships when sources work, break and recover: the reference's
// tests/test_refresh_fallback.py, ported, plus per-provider isolation and the parity golden (the published directory
// the reference makes from the same refreshes, byte for byte, signatures included).
//
// Owner decision (vaulthalla-server#547, 2026-12-07): fallback prices are the latest successful scrape, never built-in
// figures. Runs the real command line against a temporary state directory and a fake web serving the real-page
// fixtures through the real fetch code.
#include "p2_support.hpp"
#include "pricebot/digest.hpp"
#include "pricebot/models.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/publish.hpp"
#include "pricebot/refresh.hpp"
#include "pricebot/state.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <set>

namespace vh::pricebot {
namespace {

using test::Bot;
using test::TempDir;

struct Published {
    Manifest manifest;
    std::map<std::string, RatingProfile> profiles;
};

Published publish_and_read(Bot& bot, const std::filesystem::path& out) {
    const auto published = bot.run({"publish", "--out", out.string()});
    EXPECT_EQ(published.code, 0) << published.out << published.err;
    const auto validated = bot.run({"validate", out.string()});
    EXPECT_EQ(validated.code, 0) << validated.out << validated.err;
    Published result;
    result.manifest = parse_manifest(test::read_file(out / "manifest.json"));
    for (const auto& ref : result.manifest.profiles)
        result.profiles.emplace(ref.profile_id, parse_rating_profile(test::read_file(out / ref.href)));
    return result;
}

bool has_stale_note(const RatingProfile& profile) {
    return std::any_of(profile.confidence.unknowns.begin(), profile.confidence.unknowns.end(),
                       [](const std::string& item) { return item.find("failed to refresh") != std::string::npos; });
}

bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

TEST(Refresh, WithoutLiveFetchesNothingAndStoresNothing) {
    TempDir dir;
    Bot bot(dir);
    const auto result = bot.run({"refresh"});
    EXPECT_EQ(result.code, 2);
    EXPECT_TRUE(contains(result.err, "--live"));
    EXPECT_TRUE(bot.web.requests.empty());
    const auto published = bot.run({"publish", "--out", (dir / "out").string()});
    EXPECT_NE(published.code, 0);
    EXPECT_TRUE(contains(published.err, "No profiles found")) << published.err;
}

TEST(Refresh, PriceBotLiveAllowsRefreshWithoutTheFlag) {
    TempDir dir;
    Bot bot(dir);
    bot.environment["PRICE_BOT_LIVE"] = "yes";
    EXPECT_EQ(bot.run({"refresh", "--provider", "storj"}).code, 0);
    EXPECT_EQ(bot.web.requests, std::vector<std::string>{"https://storj.dev/dcs/pricing/simplified"});
}

TEST(Refresh, AProviderNeverFetchedSuccessfullyPublishesNoProfile) {
    TempDir dir;
    Bot bot(dir);
    bot.web.break_provider("cloudflare-r2");
    const auto result = bot.run({"refresh", "--live"});
    EXPECT_EQ(result.code, 1);
    EXPECT_TRUE(contains(result.out, "cloudflare-r2: refresh failed")) << result.out;
    EXPECT_TRUE(contains(result.out, "backblaze-b2: stored snapshot")) << result.out;
    EXPECT_TRUE(contains(result.out, "Refresh failed for: cloudflare-r2")) << result.out;

    const Published published = publish_and_read(bot, dir / "out");
    EXPECT_TRUE(published.profiles.contains("backblaze-b2/global/standard"));
    for (const auto& [id, profile] : published.profiles) EXPECT_FALSE(id.starts_with("cloudflare-r2/")) << id;
    EXPECT_TRUE(std::filesystem::exists(dir / "out/profiles/backblaze-b2/global/standard.json.sig"));
}

TEST(Refresh, LatestSuccessfulFetchStaysPublishedMarkedFailedUntilItRecovers) {
    TempDir dir;
    Bot bot(dir);
    bot.clock.set("2026-12-07T12:00:00Z");
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    const Published first = publish_and_read(bot, dir / "v1");
    const RatingProfile& r2 = first.profiles.at("cloudflare-r2/global/standard");
    const std::string retrieved_at = r2.provenance.retrieved_at.value();
    EXPECT_EQ(r2.provenance.source_mode, SourceMode::live);
    EXPECT_EQ(r2.provenance.source_url, "https://developers.cloudflare.com/r2/platform/pricing/");
    EXPECT_EQ(r2.provenance.latest_attempt->status, AttemptStatus::succeeded);
    EXPECT_EQ(r2.effective_at, retrieved_at);
    EXPECT_FALSE(has_stale_note(r2));

    bot.clock.set("2026-12-08T12:00:00Z");
    bot.web.break_provider("cloudflare-r2");
    EXPECT_EQ(bot.run({"refresh", "--live"}).code, 1);
    const Published second = publish_and_read(bot, dir / "v2");
    const RatingProfile& stale = second.profiles.at("cloudflare-r2/global/standard");
    const LatestAttempt attempt = stale.provenance.latest_attempt.value();
    EXPECT_EQ(attempt.status, AttemptStatus::failed);
    EXPECT_EQ(attempt.failing_since, attempt.attempted_at);
    EXPECT_TRUE(contains(attempt.error.value(), "Parser sentinel")) << *attempt.error;
    // The rates and their fetch time are the earlier success's, not built-in figures.
    EXPECT_EQ(stale.provenance.retrieved_at, retrieved_at);
    EXPECT_EQ(json::dump(to_json(stale)["meters"]), json::dump(to_json(r2)["meters"]));
    EXPECT_EQ(stale.catalog_version, r2.catalog_version);
    const std::string& note = stale.confidence.unknowns.at(0);
    EXPECT_TRUE(note.starts_with("Cloudflare R2 price source has failed to refresh since ")) << note;
    EXPECT_TRUE(contains(note, retrieved_at));
    // Every R2 profile of that refresh stays, marked the same way.
    const LatestAttempt ia = second.profiles.at("cloudflare-r2/global/infrequent-access").provenance.latest_attempt.value();
    EXPECT_EQ(json::dump(to_json(ia)), json::dump(to_json(attempt)));
    // Providers that still work moved on to the new refresh.
    const RatingProfile& b2 = second.profiles.at("backblaze-b2/global/standard");
    EXPECT_NE(b2.catalog_version, r2.catalog_version);
    EXPECT_EQ(b2.provenance.latest_attempt->status, AttemptStatus::succeeded);

    bot.clock.set("2026-12-09T12:00:00Z");
    EXPECT_EQ(bot.run({"refresh", "--live"}).code, 1);
    const Published third = publish_and_read(bot, dir / "v3");
    const LatestAttempt again = third.profiles.at("cloudflare-r2/global/standard").provenance.latest_attempt.value();
    EXPECT_EQ(again.failing_since, attempt.failing_since);
    EXPECT_EQ(again.attempted_at, "2026-12-09T12:00:00Z");
    EXPECT_EQ(third.profiles.at("cloudflare-r2/global/standard").provenance.retrieved_at, retrieved_at);

    bot.clock.set("2026-12-10T12:00:00Z");
    bot.web.restore("cloudflare-r2");
    EXPECT_EQ(bot.run({"refresh", "--live"}).code, 0);
    const Published fourth = publish_and_read(bot, dir / "v4");
    const RatingProfile& recovered = fourth.profiles.at("cloudflare-r2/global/standard");
    EXPECT_EQ(recovered.provenance.latest_attempt->status, AttemptStatus::succeeded);
    EXPECT_GT(recovered.provenance.retrieved_at.value(), retrieved_at);
    EXPECT_NE(recovered.catalog_version, r2.catalog_version);
    EXPECT_FALSE(has_stale_note(recovered));
}

TEST(Refresh, ProfilesExpire72HoursAfterPublish) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    bot.clock.set("2026-12-31T23:30:00Z");
    const Published published = publish_and_read(bot, dir / "out");
    EXPECT_EQ(published.manifest.generated_at, "2026-12-31T23:30:00Z");
    for (const auto& ref : published.manifest.profiles) EXPECT_EQ(ref.expires_at, "2027-01-03T23:30:00Z");
    for (const auto& [id, profile] : published.profiles) EXPECT_EQ(profile.expires_at, "2027-01-03T23:30:00Z") << id;
}

TEST(Refresh, ManualProvidersPublishRatelessProfilesWithoutAFetch) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    for (const auto& url : bot.web.requests) {
        EXPECT_FALSE(contains(url, "min.io")) << url;
        EXPECT_FALSE(contains(url, "ceph.com")) << url;
    }
    const Published published = publish_and_read(bot, dir / "out");
    for (const char* id : {"minio/operator/manual", "ceph/operator/manual", "other/operator/manual"}) {
        const RatingProfile& profile = published.profiles.at(id);
        EXPECT_TRUE(profile.meters.empty());
        EXPECT_EQ(profile.provenance.source_mode, SourceMode::manual);
        EXPECT_EQ(profile.provenance.extra.at("manual_required"), true);
        EXPECT_FALSE(profile.provenance.retrieved_at.has_value());
        EXPECT_FALSE(profile.provenance.latest_attempt.has_value());
        ASSERT_TRUE(profile.provenance.source_snapshot_sha256.has_value());
        EXPECT_FALSE(profile.provenance.source_snapshot_sha256->has_value());
    }
}

TEST(Refresh, OneProvidersFetchFailureLeavesTheOthersStored) {
    // The AWS offer host is unreachable (a transport failure, after its retries); every page provider still refreshes.
    TempDir dir;
    Bot bot(dir);
    bot.web.break_provider("aws-s3");
    const auto result = bot.run({"refresh", "--live"});
    EXPECT_EQ(result.code, 1);
    EXPECT_TRUE(contains(result.out, "aws-s3: refresh failed, latest successful profiles kept: ConnectError: "
                                     "pricing.us-east-1.amazonaws.com unreachable"))
        << result.out;
    for (const char* key : {"cloudflare-r2", "wasabi", "backblaze-b2", "digitalocean-spaces", "storj"})
        EXPECT_TRUE(contains(result.out, std::string(key) + ": stored snapshot")) << key;
    // Three attempts with 1 s and 2 s between them, on the fake clock.
    EXPECT_EQ(bot.clock.slept(), (std::vector<std::chrono::seconds>{std::chrono::seconds(1), std::chrono::seconds(2)}));
    const FileStateStore state(dir / "state");
    const StateLoad aws = state.load("aws-s3");
    ASSERT_TRUE(aws.state.has_value());
    EXPECT_TRUE(aws.state->profiles.empty());
    EXPECT_EQ(aws.state->latest_attempt->status, AttemptStatus::failed);
    EXPECT_EQ(state.load("storj").state->profiles.size(), 2u);
}

TEST(Refresh, TransientFailuresAreRetriedAndPermanentOnesAreNot) {
    TempDir dir;
    Bot bot(dir);
    const std::string storj = "https://storj.dev/dcs/pricing/simplified";
    bot.web.fail(storj, FetchFailure{FetchFailure::Kind::http_status, "HTTP 503", 503}, 2);
    EXPECT_EQ(bot.run({"refresh", "--live", "--provider", "storj"}).code, 0);
    EXPECT_EQ(std::count(bot.web.requests.begin(), bot.web.requests.end(), storj), 3);

    bot.web.requests.clear();
    bot.web.fail(storj, FetchFailure{FetchFailure::Kind::http_status, "HTTP 404 for url '" + storj + "'", 404}, 5);
    const auto result = bot.run({"refresh", "--live", "--provider", "storj"});
    EXPECT_EQ(result.code, 1);
    EXPECT_EQ(bot.web.requests.size(), 1u);
    EXPECT_TRUE(contains(result.out, "HTTPStatusError: HTTP 404")) << result.out;
}

// The real parsers, less the profiles named in `hidden`: a provider that stops listing a storage class.
class HidingParser final : public Parser {
public:
    std::vector<RatingProfile> parse(std::string_view provider, std::string_view payload,
                                     const ParseInputs& inputs) const override {
        auto profiles = real_.parse(provider, payload, inputs);
        std::erase_if(profiles, [&](const RatingProfile& p) { return hidden.contains(p.profile_id); });
        return profiles;
    }
    std::set<std::string> hidden;

private:
    parse::InProcessParser real_;
};

TEST(Refresh, AStorageClassTheProviderStopsListingIsDropped) {
    TempDir dir;
    test::FakeWeb web;
    test::FakeClock clock;
    HidingParser parser;
    FileStateStore state(dir / "state");
    const RefreshServices services{web, parser, state, clock, dir.path()};
    ASSERT_TRUE(refresh(services, {"backblaze-b2"}).failed().empty());
    EXPECT_EQ(state.load("backblaze-b2").state->profiles.size(), 2u);
    parser.hidden.insert("backblaze-b2/global/overdrive");
    ASSERT_TRUE(refresh(services, {"backblaze-b2"}).failed().empty());
    const auto profiles = state.load("backblaze-b2").state->profiles;
    ASSERT_EQ(profiles.size(), 1u);
    EXPECT_EQ(profiles[0].profile_id, "backblaze-b2/global/standard");
}

TEST(Refresh, UnknownProviderIsAUsageError) {
    TempDir dir;
    Bot bot(dir);
    const auto result = bot.run({"refresh", "--live", "--provider", "glacier"});
    EXPECT_EQ(result.code, 2);
    EXPECT_TRUE(contains(result.err, "Unknown provider 'glacier'. Expected one of: aws-s3, cloudflare-r2")) << result.err;
    EXPECT_TRUE(bot.web.requests.empty());
}

TEST(Refresh, RecordsErrorsTruncatedTo500CodePoints) {
    EXPECT_EQ(truncate_code_points("abc", 2), "ab");
    EXPECT_EQ(truncate_code_points("\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80x", 3), "\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80");
    EXPECT_EQ(truncate_code_points("\xffz", 1), "\xff");
    EXPECT_EQ(truncate_code_points("\xe2\x82", 1), "\xe2");

    TempDir dir;
    Bot bot(dir);
    const std::string url = "https://storj.dev/dcs/pricing/simplified";
    std::string message;
    for (int i = 0; i < 600; ++i) message += "\xe2\x82\xac";  // 600 euro signs, 3 bytes each
    bot.web.fail(url, FetchFailure{FetchFailure::Kind::protocol, message, 0}, 1);
    EXPECT_EQ(bot.run({"refresh", "--live", "--provider", "storj"}).code, 1);
    const auto error = FileStateStore(dir / "state").load("storj").state->latest_attempt->error.value();
    EXPECT_EQ(error, truncate_code_points("TransportError: " + message, 500));
    EXPECT_EQ(error.size(), std::string("TransportError: ").size() + (500 - 16) * 3);
}

TEST(Refresh, StoresTheLastGoodPayloadAndItsHash) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live", "--provider", "wasabi"}).code, 0);
    const auto state = FileStateStore(dir / "state").load("wasabi").state.value();
    EXPECT_EQ(state.payload, bot.web.pages.at("https://wasabi.com/pricing"));
    EXPECT_EQ(state.snapshot_sha256, sha256_hex(*state.payload));
    EXPECT_EQ(state.profiles.at(0).provenance.source_snapshot_sha256.value(), state.snapshot_sha256);
    // A later failure keeps the payload of the success.
    bot.web.break_provider("wasabi");
    EXPECT_EQ(bot.run({"refresh", "--live", "--provider", "wasabi"}).code, 1);
    EXPECT_EQ(FileStateStore(dir / "state").load("wasabi").state->payload, state.payload);
}

TEST(CheckSources, ParsesFixturesWithoutAnyState) {
    TempDir dir;
    Bot bot(dir);
    const auto result = bot.run({"check-sources", "--fixture-dir", test::fixtures_dir().string()});
    EXPECT_EQ(result.code, 0) << result.out;
    EXPECT_TRUE(contains(result.out, "storj/global/standard (fixture): egress=0.007/gb")) << result.out;
    EXPECT_TRUE(contains(result.out, "wasabi/global/pay-as-you-go (fixture)"));
    EXPECT_TRUE(contains(result.out, "storage=7.99/tb_month"));
    EXPECT_TRUE(contains(result.out, "aws-s3/us-east-1/standard (fixture): "));
    EXPECT_FALSE(std::filesystem::exists(dir / "state"));
    EXPECT_TRUE(bot.web.requests.empty());
}

TEST(CheckSources, LiveReportsAFailingSourceAndExitsOne) {
    TempDir dir;
    Bot bot(dir);
    bot.web.break_provider("wasabi");
    const auto result = bot.run({"check-sources", "--live"});
    EXPECT_EQ(result.code, 1);
    EXPECT_TRUE(contains(result.out, "wasabi: ValueError: ")) << result.out;
    EXPECT_TRUE(contains(result.out, "storj/global/standard (live): ")) << result.out;
    EXPECT_TRUE(contains(result.out, "Parse failed for: wasabi")) << result.out;
    EXPECT_FALSE(std::filesystem::exists(dir / "state"));
}

TEST(CheckSources, NeedsExactlyOneSource) {
    TempDir dir;
    Bot bot(dir);
    EXPECT_EQ(bot.run({"check-sources"}).code, 2);
    EXPECT_EQ(bot.run({"check-sources", "--live", "--fixture-dir", "x"}).code, 2);
}

TEST(Publish, RefusesProfilesNotReadFromALiveFetch) {
    TempDir dir;
    // Parsed straight from the parser, a profile carries no source_mode; one marked fixture is refused too.
    const parse::InProcessParser parser;
    auto profiles = parser.parse("wasabi", test::read_file(test::fixtures_dir() / "wasabi.html"),
                                 {"2026-12-07T12:00:00Z", "20261207T120000Z", "abc123"});
    test::FakeClock clock;
    struct NoSigner final : Signer {
        std::string sign(std::string_view) const override { return std::string(64, '\0'); }
        std::string public_key_pem() const override { return ""; }
    } signer;
    try {
        (void)publish_profiles(profiles, signer, clock, dir / "out");
        FAIL() << "published a profile without source_mode";
    } catch (const PublishError& error) {
        EXPECT_EQ(std::string(error.what()),
                  "Refusing to publish profiles not read from a live fetch: ['wasabi/global/pay-as-you-go']");
    }
    profiles[0].provenance.source_mode = SourceMode::fixture;
    EXPECT_THROW((void)publish_profiles(profiles, signer, clock, dir / "out"), PublishError);
    EXPECT_FALSE(std::filesystem::exists(dir / "out/manifest.json"));
    EXPECT_THROW((void)publish_profiles({}, signer, clock, dir / "out"), PublishError);
}

TEST(Publish, RefusesAStateFileHoldingFixtureProfiles) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live", "--provider", "storj"}).code, 0);
    FileStateStore state(dir / "state");
    ProviderState storj = state.load("storj").state.value();
    storj.profiles[0].provenance.source_mode = SourceMode::fixture;
    state.save(storj);
    const auto result = bot.run({"publish", "--out", (dir / "out").string()});
    EXPECT_EQ(result.code, 1);
    EXPECT_TRUE(contains(result.err, "Refusing to publish profiles not read from a live fetch: ['storj/global/"))
        << result.err;
}

TEST(Publish, RemovesProfilesNoLongerPublished) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    publish_and_read(bot, dir / "out");
    ASSERT_TRUE(std::filesystem::exists(dir / "out/profiles/backblaze-b2/global/overdrive.json"));
    // B2 stops listing Overdrive.
    HidingParser parser;
    parser.hidden.insert("backblaze-b2/global/overdrive");
    FileStateStore state(dir / "state");
    ASSERT_TRUE(refresh({bot.web, parser, state, bot.clock, dir.path()}, {"backblaze-b2"}).failed().empty());
    const auto result = bot.run({"publish", "--out", (dir / "out").string()});
    EXPECT_EQ(result.code, 0);
    EXPECT_TRUE(contains(result.out, "overdrive.json (no longer published)")) << result.out;
    EXPECT_FALSE(std::filesystem::exists(dir / "out/profiles/backblaze-b2/global/overdrive.json"));
    EXPECT_FALSE(std::filesystem::exists(dir / "out/profiles/backblaze-b2/global/overdrive.json.sig"));
    EXPECT_TRUE(std::filesystem::exists(dir / "out/profiles/backblaze-b2/global/standard.json"));
    EXPECT_EQ(bot.run({"validate", (dir / "out").string()}).code, 0);
    EXPECT_EQ(parse_manifest(test::read_file(dir / "out/manifest.json")).profile_count, 21);
}

TEST(Publish, RefusesAPublicKeyFileThatIsNotThePrivateKeysHalf) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live", "--provider", "storj"}).code, 0);
    Bot other(dir);
    other.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_PATH"] = (dir / "k/new.key").string();
    other.environment["PRICE_BOT_SIGNING_PUBLIC_KEY_PATH"] = (dir / "k/new.pub").string();
    ASSERT_EQ(other.run({"keygen"}).code, 0);
    bot.environment["PRICE_BOT_SIGNING_PUBLIC_KEY_PATH"] = (dir / "k/new.pub").string();
    const auto result = bot.run({"publish", "--out", (dir / "out").string()});
    EXPECT_EQ(result.code, 1);
    EXPECT_TRUE(contains(result.err, "is not the public half")) << result.err;

    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_PATH"] = (dir / "k/missing.key").string();
    const auto missing = bot.run({"publish", "--out", (dir / "out").string()});
    EXPECT_EQ(missing.code, 1);
    EXPECT_TRUE(contains(missing.err, "keygen")) << missing.err;
}

// tests/goldens/regenerate.py's sequence through the C++ bot: three daily refreshes, R2's page broken in the last two,
// then a publish half an hour after the last refresh, signed with the TEST key. The published directory must be the
// reference's, file for file and byte for byte, signatures included.
TEST(Parity, ThePublishedDirectoryIsTheReferencesByteForByte) {
    TempDir dir;
    Bot bot(dir);
    struct Step {
        const char* time;
        bool r2_broken;
        int code;
    };
    for (const Step step : {Step{"2026-12-07T12:00:00Z", false, 0}, Step{"2026-12-08T12:00:00Z", true, 1},
                            Step{"2026-12-09T12:00:00Z", true, 1}}) {
        bot.clock.set(step.time);
        if (step.r2_broken)
            bot.web.break_provider("cloudflare-r2");
        else
            bot.web.restore("cloudflare-r2");
        const auto result = bot.run({"refresh", "--live"});
        ASSERT_EQ(result.code, step.code) << result.out << result.err;
    }
    bot.clock.set("2026-12-09T12:30:00Z");
    const auto result = bot.run({"publish", "--out", (dir / "published").string()});
    ASSERT_EQ(result.code, 0) << result.out << result.err;

    const auto expected = test::tree(test::goldens_dir() / "artifacts");
    const auto actual = test::tree(dir / "published");
    std::vector<std::string> expected_names, actual_names;
    for (const auto& [name, bytes] : expected) expected_names.push_back(name);
    for (const auto& [name, bytes] : actual) actual_names.push_back(name);
    EXPECT_EQ(actual_names, expected_names);
    std::size_t signatures = 0;
    for (const auto& [name, bytes] : expected) {
        const auto it = actual.find(name);
        if (it == actual.end()) continue;
        EXPECT_EQ(it->second, bytes) << name;
        signatures += name.ends_with(".sig") ? 1 : 0;
    }
    EXPECT_EQ(signatures, 23u);  // 22 profiles and the manifest
}

}  // namespace
}  // namespace vh::pricebot
