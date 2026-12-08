// Copyright (c) 2026 Valkyrian Labs LLC
//
// Self-confinement (host/sandbox.hpp): the policy each confined command builds (pure, no kernel), when the commands
// confine themselves and that they refuse to fetch anything when they cannot (in process, with the fake confinement of
// test::Bot), and on Linux one real-boundary test: a forked child applies the real Landlock ruleset and seccomp filter
// to temporary directories and probes them. That test never sleeps and never leaves the machine (its only connects go
// to 127.0.0.1); it skips where the kernel has no Landlock.
#include "p2_support.hpp"
#include "pricebot/contract.hpp"
#include "pricebot/daemon.hpp"
#include "pricebot/host/sandbox.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include <arpa/inet.h>
#include <csignal>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <thread>
#endif

namespace vh::pricebot {
namespace {

namespace sandbox = host::sandbox;
using sandbox::Access;
using sandbox::PathRule;
using test::Bot;
using test::TempDir;

bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

const sandbox::HostFacts kUbuntu{
    .ca_file = "/etc/ssl/certs/ca-certificates.crt",
    .ca_path = "/etc/ssl/certs",
    .resolv_conf = "/run/systemd/resolve/stub-resolv.conf",
};

// The read-only rules: name resolution's files, then the resolver and CA locations given.
std::vector<PathRule> system_rules(const std::vector<std::filesystem::path>& extra) {
    std::vector<PathRule> out;
    for (const char* path : {"/etc/nsswitch.conf", "/etc/hosts", "/etc/host.conf", "/etc/gai.conf"})
        out.push_back({path, Access::read, false});
    for (const auto& path : extra) out.push_back({path, Access::read, false});
    return out;
}

std::vector<PathRule> written(const sandbox::Policy& policy) {
    std::vector<PathRule> out;
    for (const PathRule& rule : policy.paths)
        if (rule.access == Access::read_write) out.push_back(rule);
    return out;
}

// Whether `fd` still refers to the file with this inode (a closed descriptor's number may be reused by the next open).
bool still_open(int fd, ino_t inode) {
    struct stat st {};
    return ::fstat(fd, &st) == 0 && st.st_ino == inode;
}

// ╭───────────────────────────────── POLICY ─────────────────────────────────╮

TEST(SandboxPolicy, TheBotsDirectoriesReadWriteAndOnlyWhatHttpsAndNameResolutionRead) {
    const sandbox::Policy policy =
        sandbox::build_policy({.read_write = {"/var/lib/pb/state", "/var/lib/pb/public", "/var/lib/pb/state/scratch"},
                               .read_only = {}},
                              kUbuntu);
    std::vector<PathRule> expected{
        {"/var/lib/pb/state", Access::read_write, true},
        {"/var/lib/pb/public", Access::read_write, true},  // scratch lies beneath state: no rule of its own
    };
    for (PathRule& rule : system_rules({"/run/systemd/resolve", "/etc/ssl/certs"}))
        expected.push_back(std::move(rule));
    EXPECT_EQ(policy.paths, expected);
    EXPECT_EQ(policy.tcp_connect_ports, (std::vector<std::uint16_t>{443, 53}));
}

TEST(SandboxPolicy, NothingWritableOrWholesaleOutsideTheBotsDirectories) {
    const sandbox::Policy policy =
        sandbox::build_policy({.read_write = {"/s", "/p"}, .read_only = {}}, kUbuntu);
    EXPECT_EQ(written(policy), (std::vector<PathRule>{{"/s", Access::read_write, true}, {"/p", Access::read_write, true}}));
    for (const PathRule& rule : policy.paths) {
        SCOPED_TRACE(rule.path.string());
        // Never a whole tree that holds other services' data or secrets.
        for (const char* broad : {"/", "/etc", "/etc/ssl", "/home", "/root", "/proc", "/run", "/var", "/var/lib", "/srv",
                                  "/tmp", "/usr", "/usr/lib", "/lib", "/dev", "/sys"})
            EXPECT_NE(rule.path, std::filesystem::path(broad));
        EXPECT_TRUE(rule.path.is_absolute());
    }
}

TEST(SandboxPolicy, AResolverFileOrCaBundleDirectlyInEtcIsAllowedAloneNeverAllOfEtc) {
    const sandbox::Policy policy = sandbox::build_policy(
        {.read_write = {"/s"}, .read_only = {}},
        {.ca_file = "/etc/ca-bundle.pem", .ca_path = "/etc", .resolv_conf = "/etc/resolv.conf"});
    std::vector<PathRule> expected{{"/s", Access::read_write, true}};
    for (PathRule& rule : system_rules({"/etc/resolv.conf", "/etc/ca-bundle.pem"})) expected.push_back(std::move(rule));
    EXPECT_EQ(policy.paths, expected);
}

TEST(SandboxPolicy, ADistributionsOwnCaAndResolverLayout) {
    // Fedora: the bundle is extracted under /etc/pki; NetworkManager owns the resolver file.
    const sandbox::Policy policy = sandbox::build_policy(
        {.read_write = {"/s"}, .read_only = {}},
        {.ca_file = "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
         .ca_path = "",
         .resolv_conf = "/run/NetworkManager/resolv.conf"});
    std::vector<PathRule> expected{{"/s", Access::read_write, true}};
    for (PathRule& rule : system_rules({"/run/NetworkManager", "/etc/pki/ca-trust/extracted/pem"}))
        expected.push_back(std::move(rule));
    EXPECT_EQ(policy.paths, expected);
}

TEST(SandboxPolicy, UnknownHostFactsAddNothingAndAFixtureDirectoryIsReadOnly) {
    const sandbox::Policy policy = sandbox::build_policy({.read_write = {}, .read_only = {"tests/fixtures/providers/"}}, {});
    std::vector<PathRule> expected{{"tests/fixtures/providers", Access::read, true}};
    for (PathRule& rule : system_rules({})) expected.push_back(std::move(rule));
    EXPECT_EQ(policy.paths, expected);
    EXPECT_TRUE(written(policy).empty());
}

TEST(SandboxPolicy, TrailingSeparatorsAndDotsNameTheSameDirectory) {
    const sandbox::Policy policy =
        sandbox::build_policy({.read_write = {"/srv/state/", "/srv/state/./scratch", "/srv/statefoo"}, .read_only = {}}, {});
    EXPECT_EQ(written(policy), (std::vector<PathRule>{{"/srv/state", Access::read_write, true},
                                                      {"/srv/statefoo", Access::read_write, true}}));
}

TEST(SandboxPolicy, HostFactsComeFromLibcurlAndTheResolverFile) {
    const sandbox::HostFacts facts = sandbox::host_facts();
    for (const auto& path : {facts.ca_file, facts.ca_path, facts.resolv_conf})
        if (!path.empty()) {
            EXPECT_TRUE(path.is_absolute()) << path;
        }
}

// ╭──────────────────────────── WHEN COMMANDS CONFINE ────────────────────────────╮

TEST(SandboxCli, RunConfinesItselfToItsDirectoriesBeforeTheFirstRequest) {
    TempDir dir;
    Bot bot(dir);
    std::size_t requests_at_confinement = 99;
    bool health_at_confinement = true;
    const auto record = bot.confine();
    const cli::Services services{
        .transport = [&] { return std::make_unique<test::SharedWeb>(bot.web); },
        .clock = &bot.clock,
        .scratch_dir = dir / "scratch",
        .stop = &bot.stop,
        .random_unit = [] { return 0.5; },
        .confine =
            [&](const sandbox::Policy& policy) {
                requests_at_confinement = bot.web.requests.size();
                health_at_confinement = std::filesystem::exists(dir / "public/health.json");
                return record(policy);
            },
    };
    bot.clock.on_wait = [&](std::size_t) { bot.stop.request_stop(); };
    std::ostringstream out, err;
    ASSERT_EQ(cli::run({"run"}, bot.environment, out, err, services), contract::exit_code::kStopped) << err.str();
    EXPECT_EQ(requests_at_confinement, 0u);
    EXPECT_FALSE(health_at_confinement);
    EXPECT_FALSE(bot.web.requests.empty());
    ASSERT_EQ(bot.policies.size(), 1u);
    EXPECT_EQ(written(bot.policies[0]), (std::vector<PathRule>{{dir / "state", Access::read_write, true},
                                                                {dir / "public", Access::read_write, true},
                                                                {dir / "scratch", Access::read_write, true}}));
    EXPECT_EQ(bot.policies[0].tcp_connect_ports, (std::vector<std::uint16_t>{443, 53}));
    EXPECT_TRUE(contains(err.str(), "sandbox: Landlock ABI 4 (files and TCP), seccomp filter on")) << err.str();
}

TEST(SandboxCli, RunReportsTheSandboxInHealth) {
    for (const bool network : {true, false}) {
        SCOPED_TRACE(network ? "ABI 4" : "ABI 3");
        TempDir dir;
        Bot bot(dir);
        bot.confinement = {.landlock_abi = network ? 4 : 3, .filesystem = true, .network = network, .seccomp = true,
                           .detail = ""};
        bot.clock.on_wait = [&](std::size_t) { bot.stop.request_stop(); };
        const auto result = bot.run({"run"});
        ASSERT_EQ(result.code, 0) << result.err;
        const json::Value health = json::parse(test::read_file(dir / "public/health.json"));
        EXPECT_EQ(health.at("status"), "ok");
        EXPECT_EQ(health.at("sandbox"),
                  json::Value({{"landlock_abi", network ? 4 : 3}, {"network_rules", network}, {"seccomp", true}}));
        if (!network) {
            EXPECT_TRUE(contains(result.err, "files only")) << result.err;
        }
    }
}

TEST(SandboxCli, RunThatCannotConfineItselfExits77WithoutARequest) {
    struct Case {
        const char* name;
        std::optional<sandbox::Report> report;  // nullopt: the build has no confinement at all
    };
    const std::vector<Case> cases{
        {"no Landlock", sandbox::Report{.landlock_abi = 0, .detail = "Landlock is not available"}},
        {"Landlock refused", sandbox::Report{.landlock_abi = 4, .detail = "landlock_restrict_self: EPERM"}},
        {"no seccomp", sandbox::Report{.landlock_abi = 4, .filesystem = true, .network = true, .seccomp = false,
                                       .detail = "seccomp: EINVAL"}},
        {"no confinement in this build", std::nullopt},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        TempDir dir;
        Bot bot(dir);
        std::ostringstream out, err;
        cli::Services services{
            .transport = [&] { return std::make_unique<test::SharedWeb>(bot.web); },
            .clock = &bot.clock,
            .scratch_dir = dir / "scratch",
            .stop = &bot.stop,
        };
        if (c.report) {
            bot.confinement = *c.report;
            services.confine = bot.confine();
        }
        EXPECT_EQ(cli::run({"run"}, bot.environment, out, err, services), contract::exit_code::kCannotConfine);
        EXPECT_EQ(contract::exit_code::kCannotConfine, 77);
        EXPECT_TRUE(bot.web.requests.empty());
        EXPECT_FALSE(std::filesystem::exists(dir / "public/health.json"));
        EXPECT_TRUE(contains(err.str(), "cannot confine itself")) << err.str();
        EXPECT_TRUE(contains(err.str(), "nothing was fetched")) << err.str();
        if (c.report) {
            EXPECT_TRUE(contains(err.str(), c.report->detail)) << err.str();
        }
    }
}

TEST(SandboxCli, RunConfinesOnlyOnceTheKeyDescriptorIsClosedAndTheLockHeld) {
    TempDir dir;
    Bot bot(dir);
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    const std::string pem = test::read_file(test::test_private_key());
    ASSERT_EQ(::write(fds[1], pem.data(), pem.size()), static_cast<ssize_t>(pem.size()));
    ::close(fds[1]);
    struct stat pipe_stat {};
    ASSERT_EQ(::fstat(fds[0], &pipe_stat), 0);
    bot.environment.erase("PRICE_BOT_SIGNING_PRIVATE_KEY_PATH");
    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_FD"] = std::to_string(fds[0]);
    std::optional<bool> key_open, locked;
    const auto record = bot.confine();
    const cli::Services services{
        .transport = [&] { return std::make_unique<test::SharedWeb>(bot.web); },
        .clock = &bot.clock,
        .scratch_dir = dir / "scratch",
        .stop = &bot.stop,
        .random_unit = [] { return 0.5; },
        .confine =
            [&](const sandbox::Policy& policy) {
                key_open = still_open(fds[0], pipe_stat.st_ino);
                try {
                    const daemon::InstanceLock second(dir / "state");
                    locked = false;
                } catch (const daemon::LockHeld&) {
                    locked = true;
                }
                return record(policy);
            },
    };
    bot.clock.on_wait = [&](std::size_t) { bot.stop.request_stop(); };
    std::ostringstream out, err;
    ASSERT_EQ(cli::run({"run"}, bot.environment, out, err, services), 0) << err.str();
    EXPECT_EQ(key_open, false);
    EXPECT_EQ(locked, true);
}

TEST(SandboxCli, NothingIsConfinedWhenRunFailsEarlier) {
    TempDir dir;
    Bot bot(dir);
    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_PATH"] = (dir / "missing.key").string();
    EXPECT_EQ(bot.run({"run"}).code, contract::exit_code::kConfig);
    EXPECT_EQ(bot.run({"run", "--now"}).code, contract::exit_code::kUsage);
    EXPECT_TRUE(bot.policies.empty());
}

TEST(SandboxCli, RefreshConfinesItselfAndRefusesWhenItCannot) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live", "--provider", "storj"}).code, 0);
    ASSERT_EQ(bot.policies.size(), 1u);
    EXPECT_EQ(written(bot.policies[0]), (std::vector<PathRule>{{dir / "state", Access::read_write, true},
                                                                {dir / "scratch", Access::read_write, true}}));

    TempDir other;
    Bot refused(other);
    refused.confinement = {.landlock_abi = 0, .detail = "Landlock is not available"};
    const auto result = refused.run({"refresh", "--live"});
    EXPECT_EQ(result.code, 1);
    EXPECT_TRUE(contains(result.err, "cannot confine itself")) << result.err;
    EXPECT_TRUE(refused.web.requests.empty());
    EXPECT_FALSE(std::filesystem::exists(other / "state/storj.json"));
}

TEST(SandboxCli, CheckSourcesConfinesItselfInBothModes) {
    TempDir dir;
    Bot bot(dir);
    const auto fixtures = bot.run({"check-sources", "--fixture-dir", test::fixtures_dir().string(), "--provider", "storj"});
    ASSERT_EQ(fixtures.code, 0) << fixtures.out << fixtures.err;
    ASSERT_EQ(bot.policies.size(), 1u);
    EXPECT_TRUE(written(bot.policies[0]).empty());
    EXPECT_EQ(bot.policies[0].paths.front(), (PathRule{test::fixtures_dir().lexically_normal(), Access::read, true}));

    const auto live = bot.run({"check-sources", "--live", "--provider", "storj"});
    ASSERT_EQ(live.code, 0) << live.out << live.err;
    ASSERT_EQ(bot.policies.size(), 2u);
    EXPECT_EQ(written(bot.policies[1]), (std::vector<PathRule>{{dir / "scratch", Access::read_write, true}}));

    bot.confinement = {.landlock_abi = 4, .filesystem = true, .network = true, .seccomp = false, .detail = "seccomp"};
    const std::size_t before = bot.web.requests.size();
    const auto refused = bot.run({"check-sources", "--live", "--provider", "storj"});
    EXPECT_EQ(refused.code, 1);
    EXPECT_TRUE(contains(refused.err, "cannot confine itself")) << refused.err;
    EXPECT_EQ(bot.web.requests.size(), before);
    EXPECT_EQ(bot.run({"check-sources", "--fixture-dir", (dir / "nowhere").string()}).code, 1);
}

TEST(SandboxCli, CommandsThatNeitherFetchNorParsePagesAreNotConfined) {
    TempDir dir;
    Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live"}).code, 0);  // something to publish
    bot.policies.clear();
    bot.confinement = {.landlock_abi = 0, .detail = "would refuse"};
    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_PATH"] = (dir / "k.key").string();
    bot.environment["PRICE_BOT_SIGNING_PUBLIC_KEY_PATH"] = (dir / "k.pub").string();
    EXPECT_EQ(bot.run({"keygen"}).code, 0);
    EXPECT_EQ(bot.run({"publish", "--out", (dir / "out").string()}).code, 0);
    EXPECT_EQ(bot.run({"publish", "--release"}).code, 0);
    EXPECT_EQ(bot.run({"validate", (dir / "out").string()}).code, 0);
    EXPECT_EQ(bot.run({"contract"}).code, 0);
    EXPECT_EQ(bot.run({"--version"}).code, 0);
    EXPECT_EQ(bot.run({"--help"}).code, 0);
    EXPECT_TRUE(bot.policies.empty());
}

// ╭──────────────────────────── THE REAL BOUNDARY ────────────────────────────╮

#if defined(__linux__)

// Runs in the forked child, after the real confinement: every probe that does not behave is named in the result.
// Starts with "ok:", so a child that exec'd something else (and so wrote nothing) cannot pass.
std::string probe(const std::filesystem::path& root, const sandbox::HostFacts& facts, const sandbox::Report& report) {
    std::string failures = "ok:";
    const auto expect = [&](bool ok, const std::string& what) {
        if (!ok) failures += what + " (errno " + std::to_string(errno) + "); ";
    };
    // Inside the state and public directories: what refresh and publish do.
    const std::string inside = (root / "state/x.json").string();
    int fd = ::open(inside.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    expect(fd >= 0 && ::write(fd, "{}", 2) == 2, "write inside state");
    if (fd >= 0) ::close(fd);
    expect(::rename(inside.c_str(), (root / "state/y.json").c_str()) == 0, "rename inside state");
    expect(::mkdir((root / "public/releases").c_str(), 0755) == 0, "mkdir inside public");
    expect(::symlink("releases", (root / "public/current").c_str()) == 0, "symlink inside public");
    expect(::unlink((root / "state/y.json").c_str()) == 0, "unlink inside state");

    // Outside them: nothing, not even reading.
    errno = 0;
    expect(::open((root / "outside.txt").c_str(), O_RDONLY | O_CLOEXEC) < 0 && errno == EACCES, "read outside refused");
    errno = 0;
    expect(::open((root / "new.txt").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600) < 0 && errno == EACCES,
           "create outside refused");
    errno = 0;
    expect(::open("/etc/passwd", O_RDONLY | O_CLOEXEC) < 0 && errno == EACCES, "/etc/passwd refused");
    // Nor its metadata, which Landlock does not govern: mode, owner, extended attributes, times, truncation by path.
    const std::string outside = (root / "outside.txt").string();
    errno = 0;
    expect(::chmod(outside.c_str(), 0666) < 0 && errno == EPERM, "chmod outside refused");
    errno = 0;
    expect(::fchmodat(AT_FDCWD, outside.c_str(), 0666, 0) < 0 && errno == EPERM, "fchmodat outside refused");
    errno = 0;
    expect(::chown(outside.c_str(), ::getuid(), ::getgid()) < 0 && errno == EPERM, "chown outside refused");
    errno = 0;
    expect(::utimensat(AT_FDCWD, outside.c_str(), nullptr, 0) < 0 && errno == EPERM, "utimensat outside refused");
    errno = 0;
    expect(::setxattr(outside.c_str(), "user.pricebot", "x", 1, 0) < 0 && errno == EPERM, "setxattr outside refused");
    errno = 0;
    expect(::truncate(outside.c_str(), 0) < 0 && errno == EPERM, "truncate outside refused");
    errno = 0;
    expect(::opendir("/etc") == nullptr && errno == EACCES, "listing /etc refused");
    // What HTTPS reads stays readable.
    if (!facts.ca_file.empty()) {
        fd = ::open(facts.ca_file.c_str(), O_RDONLY | O_CLOEXEC);
        expect(fd >= 0, "CA bundle readable");
        if (fd >= 0) ::close(fd);
    }

    // No new programs, no new processes; threads still start.
    char name[] = "true";
    char* const argv[] = {name, nullptr};
    errno = 0;
    expect(::execve("/bin/true", argv, nullptr) < 0 && (errno == EPERM || errno == EACCES), "execve refused");
    errno = 0;
    const pid_t child = ::fork();
    if (child == 0) ::_exit(0);
    if (child > 0) ::waitpid(child, nullptr, 0);
    expect(child < 0 && errno == EPERM, "fork refused");
    bool ran = false;
    try {
        std::thread thread([&] { ran = true; });
        thread.join();
    } catch (const std::exception&) {
    }
    expect(ran, "a thread starts");

    // Other processes are out of reach (the test process stands in for a supervisor of the same user).
    errno = 0;
    expect(::kill(::getppid(), 0) < 0 && errno == EPERM, "signalling the parent refused");
    expect(::kill(::getpid(), 0) == 0, "signalling itself");

    // Sockets: no unix socket, a socketpair yes.
    errno = 0;
    expect(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0) < 0 && errno == EAFNOSUPPORT, "unix socket refused");
    int pair[2];
    expect(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "socketpair");
    const auto connect_local = [](std::uint16_t port) {
        const int s = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (s < 0) return errno;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const int rc = ::connect(s, reinterpret_cast<const sockaddr*>(&address), sizeof address);
        const int error = rc == 0 ? 0 : errno;
        ::close(s);
        return error;
    };
    if (report.network) {
        expect(connect_local(8080) == EACCES, "TCP connect to 127.0.0.1:8080 refused");
        expect(connect_local(443) != EACCES, "TCP connect to 127.0.0.1:443 not refused by the sandbox");
    }
    expect(report.network == (report.landlock_abi >= 4), "network rules exactly when the ABI has them");
    return failures;
}

TEST(SandboxBoundary, TheRealConfinementHoldsInAChildProcess) {
    const int abi = sandbox::landlock_abi();
    if (abi <= 0) GTEST_SKIP() << "this kernel has no Landlock (or it is filtered): nothing to test";
    TempDir dir;
    for (const char* sub : {"state", "public", "scratch"}) std::filesystem::create_directories(dir / sub);
    test::write_file(dir / "outside.txt", "not for the bot");
    std::filesystem::permissions(dir / "outside.txt", std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    const auto mtime_before = std::filesystem::last_write_time(dir / "outside.txt");

    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::close(fds[0]);
        std::string result;
        try {
            const sandbox::HostFacts facts = sandbox::host_facts();
            const sandbox::Report report = sandbox::apply(sandbox::build_policy(
                {.read_write = {dir / "state", dir / "public", dir / "scratch"}, .read_only = {}}, facts));
            result = report.confined() ? probe(dir.path(), facts, report) : "apply failed: " + report.detail;
        } catch (const std::exception& error) {
            result = std::string("exception: ") + error.what();
        }
        const ssize_t written_bytes = ::write(fds[1], result.data(), result.size());
        ::_exit(written_bytes == static_cast<ssize_t>(result.size()) ? 0 : 3);
    }
    ::close(fds[1]);
    std::string result;
    char buffer[512];
    for (ssize_t n; (n = ::read(fds[0], buffer, sizeof buffer)) > 0;) result.append(buffer, static_cast<std::size_t>(n));
    ::close(fds[0]);
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status)) << "the child died of signal " << (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    EXPECT_EQ(WEXITSTATUS(status), 0);
    EXPECT_EQ(result, "ok:") << "Landlock ABI " << abi;
    // The child's confinement never reached this process, and the file outside is as it was.
    EXPECT_EQ(test::read_file(dir / "outside.txt"), "not for the bot");
    EXPECT_EQ(std::filesystem::status(dir / "outside.txt").permissions(),
              std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    EXPECT_EQ(std::filesystem::last_write_time(dir / "outside.txt"), mtime_before);
}

#endif

}  // namespace
}  // namespace vh::pricebot
