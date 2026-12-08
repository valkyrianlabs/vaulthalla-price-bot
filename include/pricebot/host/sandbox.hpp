// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Self-confinement of the commands that fetch or parse (`run`, `refresh`, `check-sources`; docs/runtime-contract.md,
// "Confinement"). Applied once the configuration is parsed, the signing key read and its descriptor closed, the state
// directory's lock held and the directories created, and before the first request or parse. A command that cannot
// confine itself makes no request: `run` exits 77 (contract.hpp kCannotConfine), the others 1. No opt-out exists.
//
// On Linux, in this order (apply):
//   1. the process must be single-threaded (Landlock confines only the calling thread and the threads it starts);
//   2. PR_SET_NO_NEW_PRIVS;
//   3. a Landlock ruleset handling every filesystem right the kernel's ABI knows: read and write beneath the bot's own
//      directories, read-only for what HTTPS and name resolution read (build_policy), nothing anywhere else, no
//      execute anywhere. On ABI >= 4 also TCP: connect only to the ports in the policy, never bind. On ABI >= 6
//      abstract unix sockets and signals are scoped to the bot itself;
//   4. a seccomp filter (classic BPF, written here: no libseccomp), synchronised to every thread (TSYNC). Default
//      allow, like the house pattern of Vaulthalla Server's preview helpers, denying what the bot never needs: new
//      programs and processes (threads only), namespaces, mounts, ptrace and other processes' memory, signals or
//      scheduling knobs aimed at other processes, bpf, keyrings, kernel modules, kexec, perf, userfaultfd, io_uring,
//      file handles, SysV IPC and POSIX message queues, memfd, terminal input injection, every socket but TCP/UDP over
//      IPv4/IPv6 (a socketpair stays allowed: libcurl wakes itself through one), and every change to a file's mode,
//      owner, extended attributes or times, and truncation by path, which Landlock does not govern and the bot never
//      needs. Another architecture's system calls kill the process.
// Elsewhere apply reports that nothing is supported, so the confined commands refuse to run.
namespace vh::pricebot::host::sandbox {

#if defined(__linux__)
inline constexpr std::string_view kKind = "landlock+seccomp";
#else
inline constexpr std::string_view kKind = "none";
#endif

// HTTPS, the only scheme the transport speaks; DNS over TCP, which the resolver falls back to when a UDP answer is
// truncated (UDP itself is outside Landlock's reach).
inline constexpr std::uint16_t kHttpsPort = 443;
inline constexpr std::uint16_t kDnsPort = 53;

enum class Access {
    read,        // read files, list directories
    read_write,  // and create, write, truncate, rename, link and remove files, directories and symlinks
};

struct PathRule {
    std::filesystem::path path;
    Access access{Access::read};
    // The bot's own directories must exist (they were created before confining): a missing one fails the
    // confinement. A system path missing on this host is skipped.
    bool required{false};

    bool operator==(const PathRule&) const = default;
};

struct Policy {
    std::vector<PathRule> paths;
    std::vector<std::uint16_t> tcp_connect_ports;
};

// The bot's own directories for one command.
struct Directories {
    std::vector<std::filesystem::path> read_write;  // state, public, scratch (TMPDIR)
    std::vector<std::filesystem::path> read_only;   // check-sources --fixture-dir
};

// Where this host keeps what HTTPS and name resolution read, found before confining (host_facts).
struct HostFacts {
    std::filesystem::path ca_file;      // libcurl's default CA bundle, symlinks resolved; empty: none
    std::filesystem::path ca_path;      // libcurl's default CA directory, symlinks resolved; empty: none
    std::filesystem::path resolv_conf;  // /etc/resolv.conf, symlinks resolved; empty: none
};

// The policy for these directories on a host like `facts`, without touching the kernel or the filesystem: the
// directories read-write, in order, less any lying beneath an earlier one; then the read-only list; TCP connect to
// 443 and 53.
[[nodiscard]] Policy build_policy(const Directories& directories, const HostFacts& facts);

// The real host's facts. Initialises libcurl (and through it OpenSSL's configuration) on the way, so neither reads
// its configuration after confinement. Never fails: what cannot be found is left empty.
[[nodiscard]] HostFacts host_facts();

// What is in force after apply (health.json "sandbox").
struct Report {
    int landlock_abi{0};      // the kernel's Landlock ABI, 0 without Landlock
    bool filesystem{false};   // the Landlock filesystem ruleset is enforced
    bool network{false};      // its TCP rules too (ABI >= 4)
    bool seccomp{false};      // the seccomp filter is installed on every thread
    std::string detail;       // why something is not in force; empty when everything is

    // What a confined command requires: Landlock's filesystem rules and the seccomp filter (the network rules are
    // applied whenever the kernel supports them, and reported, but not required).
    [[nodiscard]] bool confined() const { return filesystem && seccomp; }
};

// The kernel's Landlock ABI version; 0 when there is no Landlock (or not Linux).
[[nodiscard]] int landlock_abi();

// Confines the calling process as described above. Never weakens anything on failure: the report says what is in
// force, and a caller that finds confined() false must not go on. Irreversible.
[[nodiscard]] Report apply(const Policy& policy);

}  // namespace vh::pricebot::host::sandbox
