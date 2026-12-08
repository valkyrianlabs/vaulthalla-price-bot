// Copyright (c) 2026 Valkyrian Labs LLC
//
// pricebot-core's own plumbing for P2: SHA-256 and base64, the clock's ISO forms, atomic file writes, the state store
// (corrupt or missing state reads as "never fetched"), and the compiled-in source list.
#include "p2_support.hpp"
#include "pricebot/digest.hpp"
#include "pricebot/files.hpp"
#include "pricebot/host/openssl_signing.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/refresh.hpp"
#include "pricebot/signing.hpp"
#include "pricebot/sources.hpp"
#include "pricebot/state.hpp"

#include <gtest/gtest.h>

#include <sys/stat.h>

namespace vh::pricebot {
namespace {

using test::TempDir;

TEST(Digest, Sha256MatchesTheFips180Vectors) {
    EXPECT_EQ(sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    EXPECT_EQ(sha256_hex(std::string(1000000, 'a')), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Digest, Sha256AgreesWithOpenSslAcrossBlockBoundaries) {
    std::string data;
    for (int size = 0; size <= 300; ++size) {
        EXPECT_EQ(sha256_hex(data), host::openssl_sha256_hex(data)) << size;
        data += static_cast<char>(size * 37 + 11);
    }
}

TEST(Digest, Base64RoundTripsAndDecodesStrictly) {
    const std::vector<std::pair<std::string, std::string>> vectors{
        {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"}, {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="},
        {"foobar", "Zm9vYmFy"}, {std::string("\xff\xfe\x00\x01", 4), "//4AAQ=="}};
    for (const auto& [plain, encoded] : vectors) {
        EXPECT_EQ(base64_encode(plain), encoded);
        EXPECT_EQ(base64_decode(encoded), plain);
    }
    for (const char* bad : {"Zg", "Zg=", "Z===", "Zm9v\n", "Zm 9v", "Zh==", "Zm9=v", "=Zm9", "Zm-v", "Zm9vYg==Zg=="})
        EXPECT_FALSE(base64_decode(bad).has_value()) << bad;
}

TEST(Digest, SignatureFilesAreBase64AndANewline) {
    const std::string signature(64, '\x01');
    const std::string file = signature_file_bytes(signature);
    EXPECT_EQ(file, base64_encode(signature) + "\n");
    EXPECT_EQ(read_signature_file(file), signature);
    EXPECT_EQ(read_signature_file("  " + base64_encode(signature) + " \r\n"), signature);
    EXPECT_FALSE(read_signature_file(base64_encode(std::string(63, 'x'))).has_value());
    EXPECT_FALSE(read_signature_file("not base64!").has_value());
}

TEST(ClockFormats, IsoAndCatalogVersionsAreTheReferences) {
    const auto t = parse_iso_utc("2026-12-07T12:00:00Z");
    ASSERT_TRUE(t.has_value());
    EXPECT_EQ(iso_utc(*t), "2026-12-07T12:00:00Z");
    EXPECT_EQ(catalog_version_at(*t), "20261207T120000Z");
    EXPECT_EQ(iso_utc(*t + std::chrono::hours(72)), "2026-12-10T12:00:00Z");
    EXPECT_EQ(iso_utc(*parse_iso_utc("2028-02-28T23:59:59Z") + std::chrono::seconds(1)), "2028-02-29T00:00:00Z");
    EXPECT_EQ(iso_utc(Seconds{}), "1970-01-01T00:00:00Z");
    for (const char* bad : {"2026-12-07T12:00:00", "2026-12-07 12:00:00Z", "2026-02-30T00:00:00Z", "2026-13-01T00:00:00Z",
                            "2026-12-07T24:00:00Z", "2026-12-07T12:00:00.5Z", "2026-12-07T12:00:00+00:00"})
        EXPECT_FALSE(parse_iso_utc(bad).has_value()) << bad;
}

mode_t mode_of(const std::filesystem::path& path) {
    struct stat st{};
    EXPECT_EQ(::stat(path.c_str(), &st), 0);
    return st.st_mode & 07777;
}

std::size_t entries(const std::filesystem::path& directory) {
    return static_cast<std::size_t>(std::distance(std::filesystem::directory_iterator(directory), {}));
}

TEST(Files, WriteAtomicReplacesTheFileAndLeavesNoTemporary) {
    TempDir dir;
    const auto path = dir / "state.json";
    files::write_atomic(path, "first");
    files::write_atomic(path, "second", 0600);
    EXPECT_EQ(files::read(path), "second");
    EXPECT_EQ(static_cast<unsigned>(mode_of(path) & 0077), 0u);
    EXPECT_EQ(entries(dir.path()), 1u);
}

TEST(Files, AFailedWriteLeavesTheOldFileIntact) {
    TempDir dir;
    const auto path = dir / "state.json";
    files::write_atomic(path, "good");
    // The temporary cannot be created in a read-only directory: the old file stays, nothing is left behind.
    std::filesystem::permissions(dir.path(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    if (::access(dir.path().c_str(), W_OK) == 0) GTEST_SKIP() << "running with permission to write anywhere";
    EXPECT_THROW(files::write_atomic(path, "bad"), std::system_error);
    std::filesystem::permissions(dir.path(), std::filesystem::perms::owner_all);
    EXPECT_EQ(files::read(path), "good");
    EXPECT_EQ(entries(dir.path()), 1u);
}

TEST(Files, AFailedRenameRemovesTheTemporary) {
    TempDir dir;
    std::filesystem::create_directories(dir / "occupied/child");
    EXPECT_THROW(files::write_atomic(dir / "occupied", "x"), std::system_error);
    EXPECT_EQ(entries(dir.path()), 1u);
    EXPECT_TRUE(std::filesystem::is_directory(dir / "occupied/child"));
}

TEST(Files, CreateExclusiveNeverReplaces) {
    TempDir dir;
    const auto path = dir / "key";
    files::create_exclusive(path, "one", 0600);
    try {
        files::create_exclusive(path, "two", 0600);
        FAIL() << "replaced an existing file";
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), std::errc::file_exists);
    }
    EXPECT_EQ(files::read(path), "one");
    EXPECT_EQ(entries(dir.path()), 1u);
}

ProviderState sample_state() {
    const parse::InProcessParser parser;
    const std::string page = test::read_file(test::fixtures_dir() / "storj.html");
    ProviderState state{.provider = "storj"};
    state.profiles = parser.parse("storj", page, {"2026-12-07T12:00:00Z", "20261207T120000Z", sha256_hex(page)});
    state.catalog_version = "20261207T120000Z";
    state.retrieved_at = "2026-12-07T12:00:00Z";
    state.snapshot_sha256 = sha256_hex(page);
    state.payload = page;
    state.latest_attempt = LatestAttempt{AttemptStatus::failed, "2026-12-09T12:00:00Z", "2026-12-08T12:00:00Z", "ValueError: x"};
    return state;
}

TEST(State, RoundTripsEveryField) {
    TempDir dir;
    FileStateStore store(dir / "state");
    EXPECT_FALSE(store.load("storj").state.has_value());
    EXPECT_TRUE(store.load("storj").problem.empty());
    const ProviderState state = sample_state();
    store.save(state);
    const StateLoad loaded = store.load("storj");
    ASSERT_TRUE(loaded.state.has_value()) << loaded.problem;
    EXPECT_EQ(state_bytes(*loaded.state), state_bytes(state));
    EXPECT_EQ(loaded.state->payload, state.payload);
    EXPECT_EQ(loaded.state->latest_attempt->failing_since, "2026-12-08T12:00:00Z");
    EXPECT_EQ(test::read_file(store.path_for("storj")), state_bytes(state));
    EXPECT_THROW((void)store.path_for("../etc"), std::invalid_argument);
}

TEST(State, CorruptStateReadsAsNeverFetched) {
    TempDir dir;
    FileStateStore store(dir / "state");
    store.save(sample_state());
    const std::string good = test::read_file(store.path_for("storj"));
    const auto with = [&](std::string_view from, std::string_view to) {
        std::string bytes = good;
        const auto at = bytes.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        return bytes.replace(at, from.size(), to);
    };
    const std::vector<std::pair<std::string, std::string>> corrupt{
        {"empty", ""},
        {"truncated", good.substr(0, good.size() / 2)},
        {"not an object", "[]"},
        {"wrong format", with("price-bot.state.v1", "price-bot.state.v9")},
        {"another provider", with("\"provider\":\"storj\"", "\"provider\":\"wasabi\"")},
        {"unknown key", with("\"format\"", "\"extra\":1,\"format\"")},
        {"payload altered", with("\"payload_base64\":\"", "\"payload_base64\":\"AAAA")},
        {"profile unreadable", with("\"schema_version\":\"1.0\"", "\"schema_version\":1")},
        {"attempt unreadable", with("\"status\":\"failed\"", "\"status\":\"maybe\"")},
        {"invalid utf-8", "\xff\xfe"},
    };
    for (const auto& [name, bytes] : corrupt) {
        files::write_atomic(store.path_for("storj"), bytes);
        const StateLoad loaded = store.load("storj");
        EXPECT_FALSE(loaded.state.has_value()) << name;
        EXPECT_NE(loaded.problem.find("is unusable and was ignored"), std::string::npos) << name << ": " << loaded.problem;
    }
}

TEST(State, RefreshOverACorruptStateStartsFresh) {
    // A failure after corrupt state: failing_since starts again (the old history is gone), nothing crashes; a success
    // then replaces the file.
    TempDir dir;
    test::Bot bot(dir);
    std::filesystem::create_directories(dir / "state");
    files::write_atomic(dir / "state/storj.json", "{not json");
    bot.web.break_provider("storj");
    bot.clock.set("2026-12-08T12:00:00Z");
    const auto failed = bot.run({"refresh", "--live", "--provider", "storj"});
    EXPECT_EQ(failed.code, 1);
    EXPECT_NE(failed.err.find("storj.json is unusable and was ignored"), std::string::npos) << failed.err;
    const auto state = FileStateStore(dir / "state").load("storj").state.value();
    EXPECT_TRUE(state.profiles.empty());
    EXPECT_EQ(state.latest_attempt->failing_since, "2026-12-08T12:00:00Z");
    bot.web.restore("storj");
    EXPECT_EQ(bot.run({"refresh", "--live", "--provider", "storj"}).code, 0);
    EXPECT_EQ(FileStateStore(dir / "state").load("storj").state->profiles.size(), 2u);
}

TEST(Sources, MatchTheParsersProvidersInTheReferenceOrder) {
    std::vector<std::string> sources_keys;
    for (const auto& source : sources::all()) sources_keys.emplace_back(source.provider);
    std::vector<std::string> parser_keys;
    for (const auto& entry : parse::InProcessParser::providers()) {
        parser_keys.emplace_back(entry.key);
        EXPECT_EQ(entry.requires_fetch, sources::find(entry.key)->kind != sources::Kind::manual) << entry.key;
        if (sources::find(entry.key)->kind == sources::Kind::page) {
            EXPECT_EQ(entry.max_payload_bytes, sources::kMaxPageBytes);
        }
    }
    EXPECT_EQ(sources_keys, parser_keys);
    EXPECT_EQ(sources::kMaxPageBytes, parse::InProcessParser::kMaxPageBytes);
}

TEST(Sources, OnlyCompiledInUrlsAreFetched) {
    EXPECT_TRUE(sources::is_allowed_url("https://wasabi.com/pricing"));
    EXPECT_TRUE(sources::is_allowed_url(
        "https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/AWSDataTransfer/current/eu-west-1/index.json"));
    for (const char* url : {"https://wasabi.com/pricing/", "http://wasabi.com/pricing", "https://wasabi.com/pricing?x=1",
                            "https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/AmazonS3/current/{region}/index.json",
                            "https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/AmazonS3/current/ap-south-1/index.json",
                            "https://example.com/", ""})
        EXPECT_FALSE(sources::is_allowed_url(url)) << url;

    test::FakeWeb web;
    test::FakeClock clock;
    EXPECT_THROW((void)sources::fetch_bytes(web, clock, "https://example.com/", sources::kPageLimits), sources::FetchError);
    EXPECT_TRUE(web.requests.empty());
}

TEST(Sources, TheSizeCapHoldsEvenIfTheTransportIgnoresIt) {
    test::FakeWeb web;
    test::FakeClock clock;
    try {
        (void)sources::fetch_bytes(web, clock, "https://wasabi.com/pricing", {1500, std::chrono::seconds(1)});
        FAIL() << "accepted a body past the cap";
    } catch (const sources::FetchError& error) {
        EXPECT_EQ(error.failure().kind, FetchFailure::Kind::too_large);
        EXPECT_EQ(error.describe(), "ValueError: https://wasabi.com/pricing exceeded 1500 bytes");
    }
    EXPECT_EQ(web.requests.size(), 1u);  // not transient: no retry
}

}  // namespace
}  // namespace vh::pricebot
