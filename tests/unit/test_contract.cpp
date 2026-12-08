// Copyright (c) 2026 Valkyrian Labs LLC
//
// Change 1 of vaulthalla-server#547's revised direction: the catalog bundle and the runtime contract a supervising
// process relies on (docs/runtime-contract.md): `contract`, provider coverage, key delivery through a descriptor, run's
// exit codes, health.json liveness and stopping mid-download. In process, on the fake web and the fake clock; key
// descriptors are pipes and files opened here. No sleeps, no child processes, no network.
#include "p2_support.hpp"
#include "pricebot/contract.hpp"
#include "pricebot/daemon.hpp"
#include "pricebot/host/curl_transport.hpp"
#include "pricebot/host/openssl_signing.hpp"
#include "pricebot/models.hpp"
#include "pricebot/publish.hpp"
#include "pricebot/version.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace vh::pricebot {
namespace {

using namespace std::chrono_literals;
using test::Bot;
using test::TempDir;

constexpr std::string_view kT0 = "2026-12-07T12:00:00Z";
constexpr std::string_view kStorjUrl = "https://storj.dev/dcs/pricing/simplified";

Seconds at(std::string_view iso) { return *parse_iso_utc(iso); }

bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

host::OpenSslVerifier test_verifier() { return host::OpenSslVerifier::from_file(test::test_public_key()); }

std::string golden_bundle() { return test::read_golden("artifacts/catalog.bundle.json"); }

json::Value read_health(const TempDir& dir) { return json::parse(test::read_file(dir / "public/health.json")); }

// Runs the daemon until its first wait between cycles.
test::CliResult run_one_cycle(Bot& bot) {
    bot.clock.on_wait = [&bot](std::size_t) {
        if (bot.clock.waited().back() >= 1h) bot.stop.request_stop();
    };
    return bot.run({"run"});
}

void publish_to(Bot& bot, const std::filesystem::path& out) {
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    const auto result = bot.run({"publish", "--out", out.string()});
    ASSERT_EQ(result.code, 0) << result.err;
}

void rewrite_bundle(const std::filesystem::path& path, const std::function<void(BundleFiles&)>& change) {
    BundleFiles files = parse_bundle(test::read_file(path));
    change(files);
    test::write_file(path, bundle_bytes(files));
}

std::string validation_error(const std::function<void()>& action) {
    try {
        action();
    } catch (const ValidationError& error) {
        return error.what();
    }
    return "(no error)";
}

std::set<std::string> published_providers(const std::filesystem::path& directory) {
    std::set<std::string> out;
    const Manifest manifest = parse_manifest(test::read_file(directory / "manifest.json"));
    for (const auto& ref : manifest.profiles) out.insert(ref.provider);
    return out;
}

bool fd_is_open(int fd) { return ::fcntl(fd, F_GETFD) != -1 || errno != EBADF; }

// ╭────────────────────────────── CATALOG BUNDLE ──────────────────────────────╮

TEST(Bundle, PublishWritesItAndValidateChecksIt) {
    TempDir dir;
    Bot bot(dir);
    publish_to(bot, dir / "out");
    ASSERT_TRUE(std::filesystem::exists(dir / "out/catalog.bundle.json"));
    const BundleFiles files = parse_bundle(test::read_file(dir / "out/catalog.bundle.json"));
    EXPECT_EQ(files.size(), 46u);
    EXPECT_FALSE(files.contains("public-key.pem"));
    EXPECT_EQ(files.at("manifest.json"), test::read_file(dir / "out/manifest.json"));

    const auto validated = bot.run({"validate", (dir / "out").string()});
    EXPECT_EQ(validated.code, 0) << validated.err;
    EXPECT_TRUE(contains(validated.out, "(22 profiles, and catalog.bundle.json)")) << validated.out;
    const auto alone = bot.run({"validate", "--bundle", (dir / "out/catalog.bundle.json").string(), "--public-key",
                                test::test_public_key().string()});
    EXPECT_EQ(alone.code, 0) << alone.err;
    EXPECT_TRUE(contains(alone.out, "Validated bundle")) << alone.out;
}

TEST(Bundle, EveryReleaseCarriesIt) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(run_one_cycle(bot).code, 0);
    const auto bundle = dir / "public/current/catalog.bundle.json";
    ASSERT_TRUE(std::filesystem::exists(bundle));
    EXPECT_NO_THROW((void)validate_bundle(test::read_file(bundle), test_verifier()));
}

TEST(Bundle, ValidateDirRefusesABundleThatDisagreesWithTheDisk) {
    const std::string profile = "profiles/storj/global/standard.json";
    struct Case {
        const char* name;
        std::function<void(const std::filesystem::path& out)> damage;
        const char* expected;
    };
    const std::vector<Case> cases{
        {"a changed byte",
         [&](const auto& out) {
             rewrite_bundle(out / "catalog.bundle.json", [&](BundleFiles& files) { files[profile] += " "; });
         },
         "profiles/storj/global/standard.json differs from the file on disk"},
        {"a file missing from the bundle",
         [&](const auto& out) {
             rewrite_bundle(out / "catalog.bundle.json", [&](BundleFiles& files) { files.erase(profile); });
         },
         "does not hold profiles/storj/global/standard.json"},
        {"a file only in the bundle",
         [&](const auto& out) {
             rewrite_bundle(out / "catalog.bundle.json", [&](BundleFiles& files) { files["profiles/x/y/z.json"] = "{}\n"; });
         },
         "holds profiles/x/y/z.json, which is not on disk"},
        {"a stray file on disk, bundled too",
         [&](const auto& out) {
             test::write_file(out / "profiles/storj/global/extra.json", "{}\n");
             rewrite_bundle(out / "catalog.bundle.json",
                            [&](BundleFiles& files) { files["profiles/storj/global/extra.json"] = "{}\n"; });
         },
         "profiles/storj/global/extra.json is not listed in the manifest"},
        {"not a bundle", [&](const auto& out) { test::write_file(out / "catalog.bundle.json", "[]"); },
         "expected an object with exactly kind, schema_version and files"},
    };
    TempDir dir;
    Bot bot(dir);
    publish_to(bot, dir / "published");
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const Case& c = cases[i];
        SCOPED_TRACE(c.name);
        const auto out = dir / ("case-" + std::to_string(i));
        std::filesystem::copy(dir / "published", out, std::filesystem::copy_options::recursive);
        c.damage(out);
        const std::string error = validation_error([&] { (void)validate(out, test_verifier()); });
        EXPECT_TRUE(contains(error, c.expected)) << error;
        EXPECT_EQ(bot.run({"validate", out.string()}).code, 1);
    }
}

TEST(Bundle, ValidatesOnItsOwn) {
    const ValidationResult result = validate_bundle(golden_bundle(), test_verifier());
    EXPECT_EQ(result.manifest.profile_count, 22);
    // Under any other key nothing verifies.
    const host::OpenSslVerifier other = host::OpenSslVerifier::from_pem(host::generate_key_pair().public_key);
    EXPECT_TRUE(contains(validation_error([&] { (void)validate_bundle(golden_bundle(), other); }),
                         "manifest.json: signature verification failed"));
}

TEST(Bundle, RefusesMissingExtraAndAlteredFiles) {
    const BundleFiles golden = parse_bundle(golden_bundle());
    const std::string profile = "profiles/wasabi/global/pay-as-you-go.json";
    struct Case {
        const char* name;
        std::function<void(BundleFiles&)> change;
        const char* expected;
    };
    const std::vector<Case> cases{
        {"no manifest", [](BundleFiles& f) { f.erase("manifest.json"); }, "does not hold manifest.json"},
        {"no profile", [&](BundleFiles& f) { f.erase(profile); }, "does not hold profiles/wasabi/global/pay-as-you-go.json"},
        {"no profile signature", [&](BundleFiles& f) { f.erase(profile + ".sig"); }, "does not hold profiles/wasabi/global/pay-as-you-go.json.sig"},
        {"an unlisted profile", [&](BundleFiles& f) { f["profiles/wasabi/global/extra.json"] = f.at(profile); },
         "profiles/wasabi/global/extra.json is not listed in the manifest"},
        {"an altered profile", [&](BundleFiles& f) { f[profile].insert(1, " "); }, "Profile hash mismatch"},
        {"an altered manifest", [](BundleFiles& f) { f["manifest.json"].insert(1, " "); }, "manifest.json: signature verification failed"},
        {"another profile's signature",
         [&](BundleFiles& f) { f[profile + ".sig"] = f.at("profiles/storj/global/standard.json.sig"); },
         "pay-as-you-go.json: signature verification failed"},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        BundleFiles files = golden;
        c.change(files);
        const std::string error = validation_error([&] { (void)validate_bundle(bundle_bytes(files), test_verifier()); });
        EXPECT_TRUE(contains(error, c.expected)) << error;
    }
}

TEST(Bundle, RefusesAnythingButItsExactShape) {
    const std::vector<std::pair<std::string, std::string>> cases{
        {"not json", "invalid"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0"})", "exactly kind, schema_version and files"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0","files":{},"extra":1})", "exactly kind"},
        {R"({"kind":"vaulthalla.price_manifest","schema_version":"1.0","files":{}})", "kind is not"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"2.0","files":{}})", "schema_version is not \"1.0\""},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0","files":[]})", "files is not an object"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0","files":{"manifest.json":1}})", "is not a string"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0","files":{"../x.json":""}})", "unexpected path"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0","files":{"/x.json":""}})", "unexpected path"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0","files":{"public-key.pem":""}})", "unexpected path"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0","files":{"catalog.bundle.json":""}})", "unexpected path"},
        {R"({"kind":"vaulthalla.price_catalog_bundle","schema_version":"1.0","files":{"a":"1","a":"2"}})", "duplicate"},
    };
    for (const auto& [text, expected] : cases) {
        const std::string error = validation_error([&] { (void)parse_bundle(text); });
        EXPECT_TRUE(contains(error, expected)) << text << " -> " << error;
    }
}

TEST(Bundle, NeitherWrittenNorReadOver16MiB) {
    BundleFiles big{{"manifest.json", std::string(kMaxBundleBytes, 'x')}};
    EXPECT_THROW((void)bundle_bytes(big), PublishError);
    EXPECT_THROW((void)bundle_bytes({{"manifest.json", std::string("\xff\xfe")}}), PublishError);  // not UTF-8
    EXPECT_TRUE(contains(validation_error([] { (void)parse_bundle(std::string(kMaxBundleBytes + 1, ' ')); }), "larger than"));

    TempDir dir;
    test::write_file(dir / "big.json", std::string(kMaxBundleBytes + 1, ' '));
    EXPECT_TRUE(contains(validation_error([&] { (void)read_bundle_file(dir / "big.json"); }), "larger than"));
    Bot bot(dir);
    const auto result = bot.run({"validate", "--bundle", (dir / "big.json").string()});
    EXPECT_EQ(result.code, 1);
    EXPECT_TRUE(contains(result.err, "larger than")) << result.err;
}

TEST(Bundle, ValidateTakesADirectoryOrABundleNotBoth) {
    TempDir dir;
    Bot bot(dir);
    EXPECT_EQ(bot.run({"validate"}).code, 2);
    EXPECT_EQ(bot.run({"validate", dir.path().string(), "--bundle", (dir / "b.json").string()}).code, 2);
}

// ╭───────────────────────────────── CONTRACT ─────────────────────────────────╮

TEST(Contract, PrintsOneLineOfJson) {
    TempDir dir;
    Bot bot(dir);
    const auto result = bot.run({"contract"});
    ASSERT_EQ(result.code, 0);
    ASSERT_TRUE(result.out.ends_with("\n"));
    EXPECT_EQ(std::count(result.out.begin(), result.out.end(), '\n'), 1);
    const json::Value document = json::parse(result.out);
    EXPECT_EQ(document.size(), 7u);
    EXPECT_EQ(document.at("contract"), 1);
    EXPECT_EQ(document.at("artifact_format"), "1.0");
    EXPECT_EQ(document.at("bundle"), "1.0");
    EXPECT_EQ(document.at("version"), std::string(version()));
    if (commit().empty()) {
        EXPECT_TRUE(document.at("commit").is_null());
    } else {
        EXPECT_EQ(document.at("commit"), std::string(commit()));
    }
    EXPECT_EQ(document.at("commands"), json::parse(R"(["run","refresh","publish","validate","check-sources","keygen","contract"])"));
    EXPECT_EQ(document.at("artifact_format"), Manifest{}.schema_version);
    EXPECT_EQ(document.at("bundle"), std::string(kBundleSchemaVersion));
#if defined(__linux__)
    EXPECT_EQ(document.at("sandbox"), "landlock+seccomp");
#else
    EXPECT_EQ(document.at("sandbox"), "none");
#endif
    // Keys sorted, so the line is stable.
    EXPECT_TRUE(contains(result.out, R"("contract":1,"sandbox":")")) << result.out;
    EXPECT_TRUE(bot.policies.empty());  // printing confines nothing
    EXPECT_EQ(bot.run({"contract", "--json"}).code, 2);
}

// ╭──────────────────────────────── COVERAGE ────────────────────────────────╮

TEST(Coverage, ParsesTheVariable) {
    const sources::Coverage every = sources::parse_coverage(std::nullopt);
    for (const auto& source : sources::all()) EXPECT_TRUE(every.covers(source.provider));
    const sources::Coverage manual_only = sources::parse_coverage("");
    EXPECT_FALSE(manual_only.covers("aws-s3"));
    EXPECT_TRUE(manual_only.covers("minio"));
    const sources::Coverage two = sources::parse_coverage("aws-s3, backblaze-b2 ,ceph");
    EXPECT_TRUE(two.covers("aws-s3"));
    EXPECT_TRUE(two.covers("backblaze-b2"));
    EXPECT_TRUE(two.covers("other"));  // manual: always
    EXPECT_FALSE(two.covers("storj"));
    EXPECT_FALSE(two.covers("nonsense"));
    for (const char* bad : {"s3", "aws-s3,", ",aws-s3", "aws-s3,,storj", " ", "AWS-S3"})
        EXPECT_THROW((void)sources::parse_coverage(std::string(bad)), std::invalid_argument) << bad;
}

TEST(Coverage, RefreshFetchesOnlyCoveredProviders) {
    TempDir dir;
    Bot bot(dir);
    bot.environment["PRICE_BOT_PROVIDERS"] = "storj";
    const auto result = bot.run({"refresh", "--live"});
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_EQ(bot.web.requests, std::vector<std::string>{std::string(kStorjUrl)});
    EXPECT_TRUE(std::filesystem::exists(dir / "state/storj.json"));
    EXPECT_TRUE(std::filesystem::exists(dir / "state/minio.json"));  // manual providers are always refreshed
    EXPECT_FALSE(std::filesystem::exists(dir / "state/aws-s3.json"));

    bot.web.requests.clear();
    const auto outside = bot.run({"refresh", "--live", "--provider", "wasabi"});
    EXPECT_EQ(outside.code, 2);
    EXPECT_TRUE(contains(outside.err, "not covered by PRICE_BOT_PROVIDERS")) << outside.err;
    EXPECT_TRUE(bot.web.requests.empty());

    bot.environment["PRICE_BOT_PROVIDERS"] = "storj,s4";
    const auto unknown = bot.run({"refresh", "--live"});
    EXPECT_EQ(unknown.code, 1);
    EXPECT_TRUE(contains(unknown.err, "unknown provider 's4'")) << unknown.err;
    EXPECT_TRUE(bot.web.requests.empty());
}

TEST(Coverage, AProviderDroppedFromCoverageKeepsItsStateButIsNotPublished) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    const std::string aws_state = test::read_file(dir / "state/aws-s3.json");
    bot.environment["PRICE_BOT_PROVIDERS"] = "storj";
    ASSERT_EQ(bot.run({"publish", "--out", (dir / "out").string()}).code, 0);
    EXPECT_EQ(published_providers(dir / "out"), (std::set<std::string>{"ceph", "minio", "other", "storj"}));
    EXPECT_EQ(test::read_file(dir / "state/aws-s3.json"), aws_state);
    EXPECT_EQ(bot.run({"validate", (dir / "out").string()}).code, 0);
    // Back in coverage, its last successful profiles are published again without a fetch.
    bot.environment.erase("PRICE_BOT_PROVIDERS");
    ASSERT_EQ(bot.run({"publish", "--out", (dir / "out").string()}).code, 0);
    EXPECT_TRUE(published_providers(dir / "out").contains("aws-s3"));
}

TEST(Coverage, SetAndEmptyPublishesManualProvidersAndFetchesNothing) {
    TempDir dir;
    Bot bot(dir);
    bot.environment["PRICE_BOT_PROVIDERS"] = "";
    const auto result = run_one_cycle(bot);
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(bot.web.requests.empty());
    EXPECT_EQ(published_providers(dir / "public/current"), (std::set<std::string>{"ceph", "minio", "other"}));
    const json::Value health = read_health(dir);
    EXPECT_EQ(health.at("status"), "ok");
    EXPECT_EQ(health.at("providers").size(), 3u);
}

TEST(Coverage, RunRefreshesAndReportsOnlyCoveredProviders) {
    TempDir dir;
    {
        Bot first(dir);
        first.environment["PRICE_BOT_PROVIDERS"] = "storj";
        ASSERT_EQ(run_one_cycle(first).code, 0);
        EXPECT_EQ(first.web.requests, std::vector<std::string>{std::string(kStorjUrl)});
        const json::Value health = read_health(dir);
        EXPECT_EQ(health.at("status"), "ok");  // the providers left out are not "never fetched"
        std::set<std::string> listed;
        for (const auto& [name, entry] : health.at("providers").items()) listed.insert(name);
        EXPECT_EQ(listed, (std::set<std::string>{"ceph", "minio", "other", "storj"}));
    }
    // A restart within the interval publishes from state: the uncovered providers are not "never attempted".
    Bot second(dir);
    second.environment["PRICE_BOT_PROVIDERS"] = "storj";
    second.clock.set("2026-12-07T13:00:00Z");
    const auto result = run_one_cycle(second);
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_TRUE(contains(result.err, "state is fresh")) << result.err;
    EXPECT_TRUE(second.web.requests.empty());
}

TEST(Coverage, AnUnknownProviderIsAConfigurationErrorForRun) {
    TempDir dir;
    Bot bot(dir);
    bot.environment["PRICE_BOT_PROVIDERS"] = "aws-s3,glacier";
    const auto result = bot.run({"run"});
    EXPECT_EQ(result.code, contract::exit_code::kConfig);
    EXPECT_TRUE(contains(result.err, "glacier")) << result.err;
    EXPECT_TRUE(bot.web.requests.empty());
}

// ╭──────────────────────────────── KEY DELIVERY ────────────────────────────────╮

class KeyDelivery : public ::testing::Test {
protected:
    void SetUp() override {
        bot.environment.erase("PRICE_BOT_SIGNING_PRIVATE_KEY_PATH");
        ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    }

    // A pipe holding `bytes`, write end closed: the read end, as a supervisor would pass it.
    static int pipe_with(const std::string& bytes) {
        int fds[2];
        if (::pipe(fds) != 0) throw std::runtime_error("pipe failed");
        if (::write(fds[1], bytes.data(), bytes.size()) != static_cast<ssize_t>(bytes.size())) throw std::runtime_error("write");
        ::close(fds[1]);
        return fds[0];
    }

    TempDir dir;
    Bot bot{dir};
};

TEST_F(KeyDelivery, ReadsThePrivateKeyFromAnInheritedDescriptorOnceAndClosesIt) {
    const int fd = pipe_with(test::read_file(test::test_private_key()));
    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_FD"] = std::to_string(fd);
    const auto result = run_one_cycle(bot);
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_FALSE(fd_is_open(fd));
    // Signed with that key; public-key.pem derived from it.
    EXPECT_NO_THROW((void)validate(dir / "public/current", test_verifier()));
    EXPECT_EQ(test::read_file(dir / "public/current/public-key.pem"), test::read_file(test::test_public_key()));
}

TEST_F(KeyDelivery, AFileDescriptorWorksForPublishToo) {
    const int fd = ::open(test::test_private_key().c_str(), O_RDONLY);
    ASSERT_GE(fd, 0);
    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_FD"] = std::to_string(fd);
    const auto result = bot.run({"publish", "--out", (dir / "out").string()});
    ASSERT_EQ(result.code, 0) << result.err;
    EXPECT_FALSE(fd_is_open(fd));
}

TEST_F(KeyDelivery, ThePublicKeyPathIsOptionalAndMustMatchWhenGiven) {
    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_PATH"] = test::test_private_key().string();
    bot.environment.erase("PRICE_BOT_SIGNING_PUBLIC_KEY_PATH");
    EXPECT_EQ(bot.run({"publish", "--out", (dir / "out").string()}).code, 0);

    bot.environment["PRICE_BOT_SIGNING_PUBLIC_KEY_PATH"] = (dir / "missing.pub").string();
    const auto missing = bot.run({"run"});
    EXPECT_EQ(missing.code, contract::exit_code::kConfig);
    EXPECT_TRUE(contains(missing.err, "PRICE_BOT_SIGNING_PUBLIC_KEY_PATH")) << missing.err;

    test::write_file(dir / "other.pub", host::generate_key_pair().public_key);
    bot.environment["PRICE_BOT_SIGNING_PUBLIC_KEY_PATH"] = (dir / "other.pub").string();
    const auto mismatched = bot.run({"run"});
    EXPECT_EQ(mismatched.code, contract::exit_code::kConfig);
    EXPECT_TRUE(contains(mismatched.err, "is not the public half")) << mismatched.err;
    EXPECT_EQ(bot.run({"publish", "--out", (dir / "out").string()}).code, 1);
}

TEST_F(KeyDelivery, BadDeliveryIsAConfigurationError) {
    // Each case sets the environment and returns the descriptor it opened (-1: none), which must end up closed.
    struct Case {
        const char* name;
        std::function<int(cli::Environment&)> set;
        const char* expected;
    };
    const auto fd_holding = [](cli::Environment& env, const std::string& bytes) {
        const int fd = pipe_with(bytes);
        env["PRICE_BOT_SIGNING_PRIVATE_KEY_FD"] = std::to_string(fd);
        return fd;
    };
    const auto fd_text = [](std::string text) {
        return [text](cli::Environment& env) {
            env["PRICE_BOT_SIGNING_PRIVATE_KEY_FD"] = text;
            return -1;
        };
    };
    const std::vector<Case> cases{
        {"both",
         [](cli::Environment& env) {
             env["PRICE_BOT_SIGNING_PRIVATE_KEY_PATH"] = test::test_private_key().string();
             env["PRICE_BOT_SIGNING_PRIVATE_KEY_FD"] = "0";
             return -1;
         },
         "not both"},
        {"not a number", fd_text("three"), "file descriptor number"},
        {"negative", fd_text("-1"), "file descriptor number"},
        {"too large", fd_text("99999999999"), "file descriptor number"},
        {"not open", fd_text("4000"), "file descriptor 4000"},
        {"no key in it", [&](cli::Environment& env) { return fd_holding(env, "not a key\n"); }, "cannot read the private key"},
        {"a public key in it", [&](cli::Environment& env) { return fd_holding(env, test::read_file(test::test_public_key())); },
         "cannot read the private key"},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        Bot run_bot(dir);
        run_bot.environment.erase("PRICE_BOT_SIGNING_PRIVATE_KEY_PATH");
        const int fd = c.set(run_bot.environment);
        const auto result = run_bot.run({"run"});
        EXPECT_EQ(result.code, contract::exit_code::kConfig);
        EXPECT_TRUE(contains(result.err, c.expected)) << result.err;
        EXPECT_TRUE(run_bot.web.requests.empty());
        if (fd >= 0) {
            EXPECT_FALSE(fd_is_open(fd));  // closed even though it held no usable key
        }
    }
}

// ╭──────────────────────────────── EXIT CODES ────────────────────────────────╮

TEST(RunExitCodes, UsageErrorsAre64AndOtherCommandsKeepTwo) {
    TempDir dir;
    Bot bot(dir);
    EXPECT_EQ(bot.run({"run", "--now"}).code, contract::exit_code::kUsage);
    EXPECT_EQ(bot.run({"run", "extra"}).code, contract::exit_code::kUsage);
    EXPECT_EQ(bot.run({"publish", "--now"}).code, 2);
    EXPECT_TRUE(bot.web.requests.empty());
}

TEST(RunExitCodes, ALockHeldByAnotherInstanceIs75) {
    TempDir dir;
    Bot bot(dir);
    const daemon::InstanceLock standalone(dir / "state");
    const auto result = bot.run({"run"});
    EXPECT_EQ(result.code, contract::exit_code::kLockHeld);
    EXPECT_TRUE(bot.web.requests.empty());
}

// ╭───────────────────────────────── LIVENESS ─────────────────────────────────╮

TEST(Liveness, HealthIsWrittenAtStartBeforeTheFirstRefresh) {
    TempDir dir;
    Bot bot(dir);
    std::optional<json::Value> at_first_fetch;
    bot.web.on_chunk = [&](const std::string&, std::size_t) {
        if (!at_first_fetch) at_first_fetch = read_health(dir);
    };
    ASSERT_EQ(run_one_cycle(bot).code, 0);
    ASSERT_TRUE(at_first_fetch);
    EXPECT_EQ(at_first_fetch->at("status"), "starting");
    EXPECT_EQ(at_first_fetch->at("pid"), static_cast<long long>(::getpid()));
    EXPECT_EQ(at_first_fetch->at("contract"), contract::kVersion);
    EXPECT_EQ(at_first_fetch->at("started_at"), kT0);
    EXPECT_EQ(at_first_fetch->at("updated_at"), kT0);
    EXPECT_TRUE(at_first_fetch->at("last_publish_at").is_null());

    const json::Value after = read_health(dir);
    EXPECT_EQ(after.at("status"), "ok");
    EXPECT_EQ(after.at("pid"), static_cast<long long>(::getpid()));
}

TEST(Liveness, StartingOnlyBeforeTheFirstCycleAndOnlyWithNothingServed) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);
    const FileStateStore state(dir / "state");
    daemon::HealthInputs inputs{.version = "1.0.0", .started_at = at(kT0), .updated_at = at(kT0), .starting = true};
    EXPECT_EQ(daemon::health_status(daemon::health_document(inputs, state)), daemon::Status::starting);
    inputs.published = true;  // a release from an earlier run is being served
    EXPECT_EQ(daemon::health_status(daemon::health_document(inputs, state)), daemon::Status::ok);
    inputs = {.version = "1.0.0", .started_at = at(kT0), .updated_at = at(kT0), .published = false, .starting = false};
    EXPECT_EQ(daemon::health_status(daemon::health_document(inputs, state)), daemon::Status::failing);
}

TEST(Liveness, AWaitLongerThanTheIntervalRewritesHealthOnTheWay) {
    TempDir dir;
    Bot bot(dir);
    bot.random_unit = 1.0;  // the longest jittered wait: 1.1 intervals
    std::optional<json::Value> midway;
    bot.clock.on_wait = [&](std::size_t n) {
        if (n == 2) {
            midway = read_health(dir);
            bot.stop.request_stop();
        }
    };
    ASSERT_EQ(bot.run({"run"}).code, 0);
    EXPECT_EQ(bot.clock.waited(), (std::vector<std::chrono::seconds>{24h, 8640s}));
    ASSERT_TRUE(midway);
    EXPECT_EQ(midway->at("updated_at"), iso_utc(at(kT0) + 24h));
    EXPECT_EQ(midway->at("status"), "ok");
}

// ╭───────────────────────────────── STOPPING ─────────────────────────────────╮

TEST(Stopping, AStopMidDownloadEndsTheRunWithinFiveSeconds) {
    // A page and the much larger AWS offers, each stopped at its third chunk.
    for (const bool aws : {false, true}) {
        SCOPED_TRACE(aws ? "aws offer" : "page");
        TempDir dir;
        Bot bot(dir);
        std::optional<Seconds> stopped_at;
        std::size_t chunks_after_stop = 0;
        bot.web.on_chunk = [&](const std::string& url, std::size_t chunk) {
            if (stopped_at) {
                ++chunks_after_stop;
                return;
            }
            const bool target = aws ? url.starts_with("https://pricing.us-east-1.amazonaws.com/") : url == kStorjUrl;
            if (target && chunk == 2) {
                stopped_at = bot.clock.now();
                bot.stop.request_stop();
            }
        };
        const auto result = bot.run({"run"});
        ASSERT_EQ(result.code, contract::exit_code::kStopped) << result.err;
        ASSERT_TRUE(stopped_at);
        EXPECT_LT(bot.clock.now() - *stopped_at, 5s);
        EXPECT_EQ(chunks_after_stop, 0u);  // the download in progress was abandoned at once
        EXPECT_TRUE(contains(result.err, "stopping")) << result.err;
        EXPECT_FALSE(std::filesystem::exists(dir / "public/current"));
        // The abandoned download is not the source's failure.
        const std::string provider = aws ? "aws-s3" : "storj";
        EXPECT_FALSE(std::filesystem::exists(dir / ("state/" + provider + ".json")));
    }
}

TEST(Stopping, TheCurlTransportStartsNothingOnceAStopIsRequested) {
    const StopSignal stop;
    stop.request_stop();
    host::CurlTransport transport(&stop);
    std::size_t received = 0;
    const auto result = transport.get(kStorjUrl, sources::kPageLimits, [&](std::string_view chunk) {
        received += chunk.size();
        return true;
    });
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().kind, FetchFailure::Kind::aborted);
    EXPECT_EQ(received, 0u);
}

}  // namespace
}  // namespace vh::pricebot
