// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/host/sandbox.hpp"

#include "pricebot/host/curl_transport.hpp"

#include <openssl/x509.h>

#include <algorithm>
#include <cstdlib>
#include <system_error>

#if defined(__linux__)
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace vh::pricebot::host::sandbox {

namespace {

bool beneath(const std::filesystem::path& path, const std::filesystem::path& root) {
    const auto [root_end, path_it] = std::mismatch(root.begin(), root.end(), path.begin(), path.end());
    return root_end == root.end();
}

// Lexically normal, without a trailing separator ("/srv/state/" and "/srv/state" are one directory).
std::filesystem::path normal(const std::filesystem::path& path) {
    std::filesystem::path out = path.lexically_normal();
    if (!out.has_filename() && out.has_relative_path()) out = out.parent_path();
    return out;
}

// A file's directory, unless that is / or /etc (then the file alone).
std::filesystem::path own_directory(const std::filesystem::path& file) {
    const auto parent = file.parent_path();
    return parent.empty() || parent == "/" || parent == "/etc" ? file : parent;
}

std::filesystem::path resolved(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path out = std::filesystem::canonical(path, ec);
    return ec ? std::filesystem::path() : out;
}

}  // namespace

// ╭───────────────────────────────── POLICY ─────────────────────────────────╮

Policy build_policy(const Directories& directories, const HostFacts& facts) {
    Policy policy;
    std::vector<std::filesystem::path> written;
    for (const auto& directory : directories.read_write) {
        const std::filesystem::path path = normal(directory);
        if (std::any_of(written.begin(), written.end(), [&](const auto& root) { return beneath(path, root); })) continue;
        written.push_back(path);
        policy.paths.push_back({path, Access::read_write, true});
    }
    for (const auto& directory : directories.read_only)
        policy.paths.push_back({normal(directory), Access::read, true});

    const auto read = [&](const std::filesystem::path& path) {
        const PathRule rule{path, Access::read, false};
        if (std::find(policy.paths.begin(), policy.paths.end(), rule) == policy.paths.end()) policy.paths.push_back(rule);
    };
    // The read-only list is what a confined refresh was seen to read (strace on Ubuntu 24.04, kernel 6.8), nothing
    // more. Deliberately absent:
    // - libraries (/usr/lib, /lib*, /etc/ld.so.cache): everything is loaded before confinement. The only on-demand
    //   loads would be NSS modules nsswitch.conf names beyond the C library's built-in `files` and `dns` (resolve,
    //   mdns, sss, systemd); each talks over a unix socket the seccomp filter refuses anyway, so whether it loads or
    //   not the C library finds it unavailable and goes on to `dns`;
    // - /etc/localtime: the bot works in UTC; the C library falls back to UTC when it cannot read it;
    // - /dev, /proc and /sys: randomness comes from getrandom(2), nothing reads process or system information.
    //
    // getaddrinfo: which sources to ask (nsswitch.conf), the local names (hosts, host.conf), and how to order the
    // addresses it gets (gai.conf).
    read("/etc/nsswitch.conf");
    read("/etc/hosts");
    read("/etc/host.conf");
    read("/etc/gai.conf");
    // The resolver configuration, re-read whenever it changes. When it is a symlink into a directory of its own (systemd-
    // resolved's /run/systemd/resolve, NetworkManager's /run/NetworkManager), that directory: the file is replaced by
    // rename there, and a rule on the file alone would lose it at the first replacement. A plain /etc/resolv.conf is
    // allowed on its own, never all of /etc.
    if (!facts.resolv_conf.empty()) read(own_directory(facts.resolv_conf));
    // The CA certificates every server is verified against: the bundle's directory (update-ca-certificates and its
    // peers replace the bundle by rename; only certificates live there), and the CA directory OpenSSL looks up
    // hashed names in when the bundle does not settle a chain.
    if (!facts.ca_file.empty()) read(own_directory(facts.ca_file));
    if (!facts.ca_path.empty() && facts.ca_path != "/" && facts.ca_path != "/etc") read(facts.ca_path);

    policy.tcp_connect_ports = {kHttpsPort, kDnsPort};
    return policy;
}

HostFacts host_facts() {
    HostFacts facts;
    CaLocations ca = default_ca_locations();
    // A libcurl built without CA locations of its own leaves them to OpenSSL's defaults (SSL_CERT_FILE and
    // SSL_CERT_DIR, else under OPENSSLDIR).
    if (ca.file.empty() && ca.path.empty()) {
        const char* file = std::getenv(X509_get_default_cert_file_env());
        const char* dir = std::getenv(X509_get_default_cert_dir_env());
        ca.file = file != nullptr ? file : X509_get_default_cert_file();
        ca.path = dir != nullptr ? dir : X509_get_default_cert_dir();
    }
    if (!ca.file.empty()) facts.ca_file = resolved(ca.file);
    if (!ca.path.empty()) facts.ca_path = resolved(ca.path);
    facts.resolv_conf = resolved("/etc/resolv.conf");
    return facts;
}

#if defined(__linux__)

// ╭──────────────────────────────── LANDLOCK ────────────────────────────────╮
// The uapi constants, so the build does not depend on how new the build host's kernel headers are: the kernel says
// which ABI it supports, and only rights it knows are ever handled.

namespace {

#ifndef __NR_landlock_create_ruleset
#define __NR_landlock_create_ruleset 444
#endif
#ifndef __NR_landlock_add_rule
#define __NR_landlock_add_rule 445
#endif
#ifndef __NR_landlock_restrict_self
#define __NR_landlock_restrict_self 446
#endif

constexpr std::uint32_t kCreateRulesetVersion = 1U << 0;
constexpr int kRulePathBeneath = 1;
constexpr int kRuleNetPort = 2;

constexpr std::uint64_t kFsExecute = 1ULL << 0;
constexpr std::uint64_t kFsWriteFile = 1ULL << 1;
constexpr std::uint64_t kFsReadFile = 1ULL << 2;
constexpr std::uint64_t kFsReadDir = 1ULL << 3;
constexpr std::uint64_t kFsRemoveDir = 1ULL << 4;
constexpr std::uint64_t kFsRemoveFile = 1ULL << 5;
constexpr std::uint64_t kFsMakeChar = 1ULL << 6;
constexpr std::uint64_t kFsMakeDir = 1ULL << 7;
constexpr std::uint64_t kFsMakeReg = 1ULL << 8;
constexpr std::uint64_t kFsMakeSock = 1ULL << 9;
constexpr std::uint64_t kFsMakeFifo = 1ULL << 10;
constexpr std::uint64_t kFsMakeBlock = 1ULL << 11;
constexpr std::uint64_t kFsMakeSym = 1ULL << 12;
constexpr std::uint64_t kFsRefer = 1ULL << 13;     // ABI 2
constexpr std::uint64_t kFsTruncate = 1ULL << 14;  // ABI 3
constexpr std::uint64_t kFsIoctlDev = 1ULL << 15;  // ABI 5
constexpr std::uint64_t kNetBindTcp = 1ULL << 0;     // ABI 4
constexpr std::uint64_t kNetConnectTcp = 1ULL << 1;  // ABI 4
constexpr std::uint64_t kScopeAbstractUnixSocket = 1ULL << 0;  // ABI 6
constexpr std::uint64_t kScopeSignal = 1ULL << 1;              // ABI 6

// struct landlock_ruleset_attr; the kernel takes the prefix its ABI knows.
struct RulesetAttr {
    std::uint64_t handled_access_fs;
    std::uint64_t handled_access_net;
    std::uint64_t scoped;
};

struct __attribute__((packed)) PathBeneathAttr {
    std::uint64_t allowed_access;
    std::int32_t parent_fd;
};

struct NetPortAttr {
    std::uint64_t allowed_access;
    std::uint64_t port;
};

// Rights that may be granted on something that is not a directory.
constexpr std::uint64_t kFileRights = kFsExecute | kFsWriteFile | kFsReadFile | kFsTruncate | kFsIoctlDev;

constexpr std::uint64_t kReadRights = kFsReadFile | kFsReadDir;
constexpr std::uint64_t kReadWriteRights = kReadRights | kFsWriteFile | kFsRemoveDir | kFsRemoveFile | kFsMakeDir |
                                           kFsMakeReg | kFsMakeSym | kFsRefer | kFsTruncate;

std::uint64_t handled_fs(int abi) {
    std::uint64_t fs = kFsExecute | kFsWriteFile | kFsReadFile | kFsReadDir | kFsRemoveDir | kFsRemoveFile | kFsMakeChar |
                       kFsMakeDir | kFsMakeReg | kFsMakeSock | kFsMakeFifo | kFsMakeBlock | kFsMakeSym;
    if (abi >= 2) fs |= kFsRefer;
    if (abi >= 3) fs |= kFsTruncate;
    if (abi >= 5) fs |= kFsIoctlDev;
    return fs;
}

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() {
        if (fd_ >= 0) ::close(fd_);
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    [[nodiscard]] int get() const { return fd_; }

private:
    int fd_;
};

std::string error_text(const std::string& what, int error = errno) { return what + ": " + std::strerror(error); }

// Adds one path rule. Returns false (with the reason in `detail`) when the rule cannot be added, or a required path
// is missing.
bool add_path(int ruleset, const PathRule& rule, std::uint64_t handled, std::string& detail) {
    const Fd fd(::open(rule.path.c_str(), O_PATH | O_CLOEXEC));
    if (fd.get() < 0) {
        if (!rule.required && (errno == ENOENT || errno == ENOTDIR || errno == EACCES)) return true;
        detail = error_text("cannot open " + rule.path.string());
        return false;
    }
    struct stat st {};
    if (::fstat(fd.get(), &st) != 0) {
        detail = error_text("cannot stat " + rule.path.string());
        return false;
    }
    std::uint64_t access = rule.access == Access::read_write ? kReadWriteRights : kReadRights;
    if (!S_ISDIR(st.st_mode)) {
        if (rule.required) {
            detail = rule.path.string() + " is not a directory";
            return false;
        }
        access &= kFileRights;
    }
    access &= handled;
    if (access == 0) return true;
    PathBeneathAttr attr{access, fd.get()};
    if (::syscall(__NR_landlock_add_rule, ruleset, kRulePathBeneath, &attr, 0U) != 0) {
        detail = error_text("landlock_add_rule " + rule.path.string());
        return false;
    }
    return true;
}

bool apply_landlock(const Policy& policy, int abi, Report& report) {
    const std::uint64_t handled = handled_fs(abi);
    RulesetAttr attr{handled, 0, 0};
    std::size_t size = sizeof(std::uint64_t);
    if (abi >= 4) {
        attr.handled_access_net = kNetBindTcp | kNetConnectTcp;
        size = 2 * sizeof(std::uint64_t);
    }
    if (abi >= 6) {
        attr.scoped = kScopeAbstractUnixSocket | kScopeSignal;
        size = sizeof(RulesetAttr);
    }
    const Fd ruleset(static_cast<int>(::syscall(__NR_landlock_create_ruleset, &attr, size, 0U)));
    if (ruleset.get() < 0) {
        report.detail = error_text("landlock_create_ruleset");
        return false;
    }
    for (const PathRule& rule : policy.paths)
        if (!add_path(ruleset.get(), rule, handled, report.detail)) return false;
    if (abi >= 4) {
        for (const std::uint16_t port : policy.tcp_connect_ports) {
            NetPortAttr net{kNetConnectTcp, port};
            if (::syscall(__NR_landlock_add_rule, ruleset.get(), kRuleNetPort, &net, 0U) != 0) {
                report.detail = error_text("landlock_add_rule port " + std::to_string(port));
                return false;
            }
        }
    }
    if (::syscall(__NR_landlock_restrict_self, ruleset.get(), 0U) != 0) {
        report.detail = error_text("landlock_restrict_self");
        return false;
    }
    report.filesystem = true;
    report.network = abi >= 4;
    return true;
}

// ╭──────────────────────────────── SECCOMP ─────────────────────────────────╮

#if defined(__x86_64__)
constexpr std::uint32_t kAuditArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr std::uint32_t kAuditArch = AUDIT_ARCH_AARCH64;
#endif

#if defined(__x86_64__) || defined(__aarch64__)

// Newer than some build hosts' headers; the same number on every architecture here. A kernel without them answers
// ENOSYS anyway, so denying them costs nothing there.
#ifndef __NR_fchmodat2
#define __NR_fchmodat2 452
#endif
#ifndef __NR_setxattrat
#define __NR_setxattrat 463
#endif
#ifndef __NR_removexattrat
#define __NR_removexattrat 466
#endif

constexpr std::uint32_t kOffsetNr = offsetof(seccomp_data, nr);
constexpr std::uint32_t kOffsetArch = offsetof(seccomp_data, arch);

// The low 32 bits of an argument (little-endian). Every argument tested here is an int or unsigned int to the kernel
// (pids, flags, socket domains, fcntl and ioctl commands; clone's flags are truncated to 32 bits too), so the low half is
// exactly what the kernel acts on and the high half is rightly ignored.
constexpr std::uint32_t arg_low(unsigned index) {
    return static_cast<std::uint32_t>(offsetof(seccomp_data, args)) + 8U * index;
}

constexpr std::uint32_t errno_action(int error) {
    return SECCOMP_RET_ERRNO | (static_cast<std::uint32_t>(error) & SECCOMP_RET_DATA);
}

// One system call's checks, each "if the argument matches, fail with this errno"; anything that gets past every check
// is allowed.
struct Check {
    enum class Kind {
        always,         // unconditionally
        equals,         // arg == value
        not_equals,     // arg != value
        not_in,         // (arg & mask) is none of values
        bits_clear,     // (arg & mask) == 0
        any_bits,       // (arg & mask) != 0
    };
    Kind kind{Kind::always};
    unsigned arg{0};
    std::uint32_t mask{0xffffffffU};
    std::vector<std::uint32_t> values{};
    int error{EPERM};
};

struct SyscallRule {
    long nr;
    std::vector<Check> checks;
};

class Program {
public:
    explicit Program() {
        load(kOffsetArch);
        jump(BPF_JEQ | BPF_K, kAuditArch, 1, 0);
        ret(SECCOMP_RET_KILL_PROCESS);
        load(kOffsetNr);
#if defined(__x86_64__)
        // x32 system calls (the same table with bit 30 set) would bypass every number below.
        jump(BPF_JGE | BPF_K, 0x40000000U, 0, 1);
        ret(errno_action(ENOSYS));
#endif
    }

    bool add(const SyscallRule& rule) {
        std::vector<sock_filter> block;
        for (const Check& check : rule.checks) append(block, check);
        block.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
        if (block.size() > 255) return false;
        jump(BPF_JEQ | BPF_K, static_cast<std::uint32_t>(rule.nr), 0, static_cast<std::uint8_t>(block.size()));
        filter_.insert(filter_.end(), block.begin(), block.end());
        return true;
    }

    std::vector<sock_filter> finish() {
        ret(SECCOMP_RET_ALLOW);
        return filter_;
    }

private:
    void load(std::uint32_t offset) { filter_.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offset)); }
    void ret(std::uint32_t action) { filter_.push_back(BPF_STMT(BPF_RET | BPF_K, action)); }
    void jump(std::uint16_t code, std::uint32_t k, std::uint8_t jt, std::uint8_t jf) {
        filter_.push_back(BPF_JUMP(static_cast<std::uint16_t>(BPF_JMP | code), k, jt, jf));
    }

    // Each check ends with "return errno" and is jumped over when the argument does not match. The system call number
    // is not needed again: every block returns.
    static void append(std::vector<sock_filter>& out, const Check& check) {
        const sock_filter deny = BPF_STMT(BPF_RET | BPF_K, errno_action(check.error));
        const sock_filter load_arg = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, arg_low(check.arg));
        const sock_filter mask = BPF_STMT(BPF_ALU | BPF_AND | BPF_K, check.mask);
        switch (check.kind) {
            case Check::Kind::always:
                out.push_back(deny);
                return;
            case Check::Kind::equals:
                out.push_back(load_arg);
                out.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, check.values.at(0), 0, 1));
                out.push_back(deny);
                return;
            case Check::Kind::not_equals:
                out.push_back(load_arg);
                out.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, check.values.at(0), 1, 0));
                out.push_back(deny);
                return;
            case Check::Kind::not_in: {
                out.push_back(load_arg);
                if (check.mask != 0xffffffffU) out.push_back(mask);
                const std::size_t count = check.values.size();
                for (std::size_t i = 0; i < count; ++i)
                    out.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, check.values[i], static_cast<std::uint8_t>(count - i), 0));
                out.push_back(deny);
                return;
            }
            case Check::Kind::bits_clear:
                out.push_back(load_arg);
                out.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, check.mask, 1, 0));
                out.push_back(deny);
                return;
            case Check::Kind::any_bits:
                out.push_back(load_arg);
                out.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, check.mask, 0, 1));
                out.push_back(deny);
                return;
        }
    }

    std::vector<sock_filter> filter_;
};

Check always(int error = EPERM) { return {.kind = Check::Kind::always, .error = error}; }
Check unless(unsigned arg, std::uint32_t value, int error = EPERM) {
    return {.kind = Check::Kind::not_equals, .arg = arg, .values = {value}, .error = error};
}
Check unless_one_of(unsigned arg, std::vector<std::uint32_t> values, int error, std::uint32_t mask = 0xffffffffU) {
    return {.kind = Check::Kind::not_in, .arg = arg, .mask = mask, .values = std::move(values), .error = error};
}
Check if_equal(unsigned arg, std::uint32_t value, int error = EPERM) {
    return {.kind = Check::Kind::equals, .arg = arg, .values = {value}, .error = error};
}

std::vector<SyscallRule> seccomp_rules() {
    const auto self = static_cast<std::uint32_t>(::getpid());
    std::vector<SyscallRule> rules;
    const auto deny = [&](long nr, int error = EPERM) { rules.push_back({nr, {always(error)}}); };

    // No new programs and no new processes; threads only (libcurl's resolver runs getaddrinfo on one), and no
    // namespaces. clone3 passes its flags in memory a filter cannot read: ENOSYS makes the C library fall back to clone.
    deny(__NR_execve);
    deny(__NR_execveat);
    constexpr std::uint32_t kNamespaces = CLONE_NEWNS | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWIPC |
                                          CLONE_NEWUTS | CLONE_NEWCGROUP;
    rules.push_back({__NR_clone,
                     {{.kind = Check::Kind::bits_clear, .arg = 0, .mask = CLONE_THREAD, .error = EPERM},
                      {.kind = Check::Kind::any_bits, .arg = 0, .mask = kNamespaces, .error = EPERM}}});
    deny(__NR_clone3, ENOSYS);
#if defined(__NR_fork)
    deny(__NR_fork);
#endif
#if defined(__NR_vfork)
    deny(__NR_vfork);
#endif
    deny(__NR_unshare);
    deny(__NR_setns);

    // Sockets: TCP and UDP over IPv4 and IPv6 only. No unix socket can be opened, so no local service (the
    // supervisor's own sockets among them) is reachable; a socketpair connects nothing outside the process, and
    // libcurl signals itself through one. Nothing listens.
    rules.push_back({__NR_socket,
                     {unless_one_of(0, {AF_INET, AF_INET6}, EAFNOSUPPORT),
                      unless_one_of(1, {SOCK_STREAM, SOCK_DGRAM}, EPERM, 0xf)}});
    rules.push_back({__NR_socketpair, {unless(0, AF_UNIX, EAFNOSUPPORT)}});
    deny(__NR_bind);
    deny(__NR_listen);
    deny(__NR_accept);
    deny(__NR_accept4);

    // Other processes: whoever supervises the bot usually runs as the same user, so the kernel's own checks would let
    // these through. Signals only to the bot itself; no ptrace, no reading or writing another process's memory, no
    // pidfds, no comparing another process's descriptors.
    deny(__NR_ptrace);
    deny(__NR_process_vm_readv);
    deny(__NR_process_vm_writev);
    deny(__NR_process_madvise);
    deny(__NR_process_mrelease);
    deny(__NR_pidfd_open);
    deny(__NR_pidfd_getfd);
    deny(__NR_pidfd_send_signal);
    deny(__NR_kcmp);
    deny(__NR_tkill);
    rules.push_back({__NR_kill, {unless(0, self)}});
    rules.push_back({__NR_tgkill, {unless(0, self)}});
    rules.push_back({__NR_rt_sigqueueinfo, {unless(0, self)}});
    rules.push_back({__NR_rt_tgsigqueueinfo, {unless(0, self)}});
    // Resource and scheduling settings: the bot's own only (pid 0).
    rules.push_back({__NR_prlimit64, {unless(0, 0)}});
    rules.push_back({__NR_setpriority, {unless(0, PRIO_PROCESS), unless(1, 0)}});
    rules.push_back({__NR_ioprio_set, {unless(0, 1 /* IOPRIO_WHO_PROCESS */), unless(1, 0)}});
    for (const long nr : {static_cast<long>(__NR_sched_setaffinity), static_cast<long>(__NR_sched_setscheduler),
                          static_cast<long>(__NR_sched_setparam), static_cast<long>(__NR_sched_setattr),
                          static_cast<long>(__NR_migrate_pages), static_cast<long>(__NR_move_pages)})
        rules.push_back({nr, {unless(0, 0)}});
    // No descriptor may be armed to signal another process, and no lease may stall another process's open.
    rules.push_back({__NR_fcntl,
                     {if_equal(1, F_SETOWN), if_equal(1, F_SETOWN_EX), if_equal(1, F_SETSIG), if_equal(1, F_SETLEASE)}});
    // Nor may it push input into a terminal it inherited (a hand-run command), which the shell would then run.
    rules.push_back({__NR_ioctl,
                     {if_equal(1, FIOSETOWN), if_equal(1, SIOCSPGRP), if_equal(1, TIOCSTI), if_equal(1, TIOCLINUX)}});

    // Kernel objects that would outlive the bot: SysV IPC and POSIX message queues.
    for (const long nr : {__NR_shmget, __NR_shmat, __NR_shmdt, __NR_shmctl, __NR_msgget, __NR_msgsnd, __NR_msgrcv,
                          __NR_msgctl, __NR_semget, __NR_semop, __NR_semtimedop, __NR_semctl, __NR_mq_open,
                          __NR_mq_unlink, __NR_mq_timedsend, __NR_mq_timedreceive, __NR_mq_notify, __NR_mq_getsetattr})
        deny(nr);

    // Mounts, the kernel and the host.
    for (const long nr : {__NR_mount, __NR_umount2, __NR_pivot_root, __NR_chroot, __NR_open_tree, __NR_move_mount,
                          __NR_fsopen, __NR_fsconfig, __NR_fsmount, __NR_fspick, __NR_mount_setattr, __NR_bpf,
                          __NR_keyctl, __NR_add_key, __NR_request_key, __NR_kexec_load, __NR_kexec_file_load,
                          __NR_init_module, __NR_finit_module, __NR_delete_module, __NR_perf_event_open,
                          __NR_userfaultfd, __NR_io_uring_setup, __NR_io_uring_enter, __NR_io_uring_register,
                          __NR_open_by_handle_at, __NR_name_to_handle_at, __NR_fanotify_init, __NR_swapon,
                          __NR_swapoff, __NR_reboot, __NR_syslog, __NR_acct})
        deny(nr);
    // An execution domain change (READ_IMPLIES_EXEC among them) is never needed.
    deny(__NR_personality);
    // No anonymous files: the bot never needs one, and with exec denied there is nothing else to use them for.
    deny(__NR_memfd_create);

    // Metadata. Landlock governs opening, creating, renaming and removing, not a file's mode, owner, extended
    // attributes or times, nor (before ABI 3) truncating it by path. Under a supervisor that shares its user, those
    // would reach every file the supervisor owns, opened or not: its data's permissions and the mtimes its own sync
    // logic reads. The bot needs none of them, on any file: modes are set when a file or directory is created
    // (open(2) and mkdir(2) with a mode), and its own truncation is ftruncate(2) on a descriptor it opened.
    for (const long nr : {static_cast<long>(__NR_fchmod), static_cast<long>(__NR_fchmodat),
                          static_cast<long>(__NR_fchmodat2), static_cast<long>(__NR_fchown),
                          static_cast<long>(__NR_fchownat), static_cast<long>(__NR_setxattr),
                          static_cast<long>(__NR_lsetxattr), static_cast<long>(__NR_fsetxattr),
                          static_cast<long>(__NR_setxattrat), static_cast<long>(__NR_removexattr),
                          static_cast<long>(__NR_lremovexattr), static_cast<long>(__NR_fremovexattr),
                          static_cast<long>(__NR_removexattrat), static_cast<long>(__NR_utimensat),
                          static_cast<long>(__NR_truncate)})
        deny(nr);
    // The legacy forms, where the architecture has them (x86_64 does, aarch64 does not).
#if defined(__NR_chmod)
    deny(__NR_chmod);
#endif
#if defined(__NR_chown)
    deny(__NR_chown);
#endif
#if defined(__NR_lchown)
    deny(__NR_lchown);
#endif
#if defined(__NR_utime)
    deny(__NR_utime);
#endif
#if defined(__NR_utimes)
    deny(__NR_utimes);
#endif
#if defined(__NR_futimesat)
    deny(__NR_futimesat);
#endif
    return rules;
}

bool apply_seccomp(Report& report) {
    Program program;
    for (const SyscallRule& rule : seccomp_rules()) {
        if (!program.add(rule)) {
            report.detail = "seccomp: a rule is too long for a BPF jump";
            return false;
        }
    }
    std::vector<sock_filter> filter = program.finish();
    if (filter.size() > BPF_MAXINSNS) {
        report.detail = "seccomp: the filter is too long";
        return false;
    }
    const sock_fprog fprog{static_cast<unsigned short>(filter.size()), filter.data()};
    if (::syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &fprog) != 0) {
        report.detail = error_text("seccomp");
        return false;
    }
    report.seccomp = true;
    return true;
}

#else

bool apply_seccomp(Report& report) {
    report.detail = "seccomp: no filter for this architecture";
    return false;
}

#endif

// The threads of this process, from /proc/self/task; -1 when that cannot be read.
long thread_count() {
    std::error_code ec;
    long count = 0;
    for (std::filesystem::directory_iterator it("/proc/self/task", ec), end; !ec && it != end; it.increment(ec)) ++count;
    return ec ? -1 : count;
}

}  // namespace

int landlock_abi() {
    const long abi = ::syscall(__NR_landlock_create_ruleset, nullptr, 0U, kCreateRulesetVersion);
    return abi < 0 ? 0 : static_cast<int>(abi);
}

Report apply(const Policy& policy) {
    Report report;
    report.landlock_abi = landlock_abi();
    if (report.landlock_abi <= 0) {
        report.detail = error_text("Landlock is not available (kernel built without it, not enabled in lsm=, or "
                                   "landlock_create_ruleset is filtered)");
        return report;
    }
    // Landlock confines the calling thread and the threads it starts afterwards, nothing older. Every command applies
    // this before starting a thread; this only catches a change that breaks that.
    if (const long threads = thread_count(); threads > 1) {
        report.detail = "the process already runs " + std::to_string(threads) + " threads";
        return report;
    }
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        report.detail = error_text("PR_SET_NO_NEW_PRIVS");
        return report;
    }
    if (!apply_landlock(policy, report.landlock_abi, report)) return report;
    (void)apply_seccomp(report);
    return report;
}

#else  // not Linux

int landlock_abi() { return 0; }

Report apply(const Policy& /*policy*/) {
    Report report;
    report.detail = "self-confinement (Landlock and seccomp) is only supported on Linux";
    return report;
}

#endif

}  // namespace vh::pricebot::host::sandbox
