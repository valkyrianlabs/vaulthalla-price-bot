// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/cli.hpp"

#include "pricebot/aws_offers.hpp"
#include "pricebot/contract.hpp"
#include "pricebot/daemon.hpp"
#include "pricebot/files.hpp"
#include "pricebot/host/openssl_signing.hpp"
#include "pricebot/host/sandbox.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/publish.hpp"
#include "pricebot/refresh.hpp"
#include "pricebot/sources.hpp"
#include "pricebot/state.hpp"
#include "pricebot/version.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cstdlib>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <system_error>

namespace vh::pricebot::cli {

namespace {

constexpr std::string_view kUsage =
    "usage: vaulthalla-price-bot <command> [options]\n"
    "\n"
    "commands:\n"
    "  run                                       the daemon: refresh, publish and wait, until SIGTERM or SIGINT\n"
    "  refresh [--live] [--provider KEY]         fetch, parse and store every provider's pricing source\n"
    "  publish [--out DIR | --release]           write the signed artifacts from the stored state (--release: as a new\n"
    "                                            release under PRICE_BOT_PUBLIC_DIR, as the daemon publishes)\n"
    "  check-sources (--live | --fixture-dir DIR) [--provider KEY]\n"
    "                                            parse each source and print the rates read; stores nothing\n"
    "  validate (DIR | --bundle FILE) [--public-key PATH]\n"
    "                                            check a published directory, or a catalog bundle on its own, against a\n"
    "                                            public key\n"
    "  keygen                                    write a new Ed25519 signing key pair (never overwrites)\n"
    "  contract                                  print the runtime contract (one line of JSON) for a supervisor\n"
    "  --version                                 print the version\n"
    "\n"
    "environment: PRICE_BOT_STATE_DIR (data/state), PRICE_BOT_PUBLIC_DIR (public/v1),\n"
    "  PRICE_BOT_SIGNING_PRIVATE_KEY_PATH (.secrets/ed25519.key) or PRICE_BOT_SIGNING_PRIVATE_KEY_FD (an inherited\n"
    "  descriptor), PRICE_BOT_SIGNING_PUBLIC_KEY_PATH (optional check; validate and keygen: .secrets/ed25519.pub),\n"
    "  PRICE_BOT_PROVIDERS (live providers to fetch and publish; unset: all), PRICE_BOT_LIVE (1 allows refresh without\n"
    "  --live), PRICE_BOT_REFRESH_INTERVAL (run: 24h; 15m to 48h), TMPDIR (AWS downloads; default <state>/scratch)\n";

constexpr std::array<std::string_view, 9> kVariables{
    "PRICE_BOT_STATE_DIR",        "PRICE_BOT_PUBLIC_DIR", "PRICE_BOT_SIGNING_PRIVATE_KEY_PATH",
    "PRICE_BOT_SIGNING_PRIVATE_KEY_FD", "PRICE_BOT_SIGNING_PUBLIC_KEY_PATH", "PRICE_BOT_PROVIDERS",
    "PRICE_BOT_LIVE",             "PRICE_BOT_REFRESH_INTERVAL", "TMPDIR"};

constexpr std::string_view kDefaultPrivateKey = ".secrets/ed25519.key";
constexpr std::string_view kDefaultPublicKey = ".secrets/ed25519.pub";

class UsageError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The environment or a key is unusable: `run` exits kConfig, other commands 1.
class ConfigError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The command cannot confine itself (host/sandbox.hpp) and must make no request: `run` exits kCannotConfine, the others 1.
class CannotConfine : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct Settings {
    std::filesystem::path state_dir{};
    std::filesystem::path public_dir{};
    std::optional<std::filesystem::path> private_key_path{};  // set (non-empty) in the environment
    std::optional<std::string> private_key_fd{};
    std::optional<std::filesystem::path> public_key_path{};
    bool live_enabled{false};
    std::string refresh_interval{};
    std::filesystem::path tmpdir{};
    std::optional<std::string> providers{};  // set, even to "" (manual providers only)

    [[nodiscard]] std::filesystem::path private_key() const { return private_key_path.value_or(kDefaultPrivateKey); }
    [[nodiscard]] std::filesystem::path public_key() const { return public_key_path.value_or(kDefaultPublicKey); }
};

Settings load_settings(const Environment& env) {
    const auto get = [&](std::string_view name, std::string_view fallback) {
        const auto it = env.find(std::string(name));
        return it == env.end() || it->second.empty() ? std::string(fallback) : it->second;
    };
    const auto set = [&](std::string_view name) -> std::optional<std::string> {
        const auto it = env.find(std::string(name));
        return it == env.end() || it->second.empty() ? std::nullopt : std::optional<std::string>(it->second);
    };
    std::string live = get("PRICE_BOT_LIVE", "0");
    for (char& c : live) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    Settings out{
        .state_dir = get("PRICE_BOT_STATE_DIR", "data/state"),
        .public_dir = get("PRICE_BOT_PUBLIC_DIR", "public/v1"),
        .private_key_fd = set("PRICE_BOT_SIGNING_PRIVATE_KEY_FD"),
        .live_enabled = live == "1" || live == "true" || live == "yes",
        .refresh_interval = get("PRICE_BOT_REFRESH_INTERVAL", ""),
        .tmpdir = get("TMPDIR", ""),
    };
    if (const auto path = set("PRICE_BOT_SIGNING_PRIVATE_KEY_PATH")) out.private_key_path = *path;
    if (const auto path = set("PRICE_BOT_SIGNING_PUBLIC_KEY_PATH")) out.public_key_path = *path;
    if (const auto it = env.find("PRICE_BOT_PROVIDERS"); it != env.end()) out.providers = it->second;
    return out;
}

sources::Coverage coverage_of(const Settings& settings) {
    try {
        return sources::parse_coverage(settings.providers);
    } catch (const std::invalid_argument& error) {
        throw ConfigError(error.what());
    }
}

// Options of one command: flags, --name VALUE / --name=VALUE, and positional arguments.
struct Options {
    std::set<std::string> flags;
    std::map<std::string, std::string> values;
    std::vector<std::string> positional;
};

Options parse_options(const std::vector<std::string>& args, const std::set<std::string>& flags,
                      const std::set<std::string>& valued, std::size_t max_positional) {
    Options out;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (!arg.starts_with("--")) {
            if (out.positional.size() >= max_positional) throw UsageError("unexpected argument " + arg);
            out.positional.push_back(arg);
            continue;
        }
        const auto eq = arg.find('=');
        const std::string name = arg.substr(0, eq);
        if (flags.contains(name) && eq == std::string::npos) {
            out.flags.insert(name);
        } else if (valued.contains(name)) {
            if (eq != std::string::npos) {
                out.values[name] = arg.substr(eq + 1);
            } else {
                if (i + 1 >= args.size()) throw UsageError(name + " needs a value");
                out.values[name] = args[++i];
            }
        } else {
            throw UsageError("unknown option " + arg + " for " + args[0]);
        }
    }
    return out;
}

std::optional<std::string> value(const Options& options, const std::string& name) {
    const auto it = options.values.find(name);
    return it == options.values.end() ? std::nullopt : std::optional<std::string>(it->second);
}

std::string join(const std::vector<std::string>& items) {
    std::string out;
    for (const auto& item : items) out += (out.empty() ? "" : ", ") + item;
    return out;
}

const Clock& clock_of(const Services& services) {
    static const SystemClock system;
    return services.clock != nullptr ? *services.clock : system;
}

// Where AWS offers are downloaded: never the system temp directory, which may be a tmpfs (memory) or shared.
std::filesystem::path scratch_of(const Services& services, const Settings& settings) {
    std::filesystem::path out = !services.scratch_dir.empty() ? services.scratch_dir
                                : !settings.tmpdir.empty()    ? settings.tmpdir
                                                              : settings.state_dir / "scratch";
    std::filesystem::create_directories(out);
    return out;
}

// Confines the process to the bot's own directories plus what HTTPS and name resolution read (host/sandbox.hpp), or
// throws CannotConfine. Every directory must exist already.
host::sandbox::Report confine(const Services& services, const host::sandbox::Directories& directories) {
    if (!services.confine) throw CannotConfine("cannot confine itself: this build has no confinement; nothing was fetched");
    const host::sandbox::Report report = services.confine(host::sandbox::build_policy(directories, host::sandbox::host_facts()));
    if (!report.confined())
        throw CannotConfine("cannot confine itself (" + std::string(host::sandbox::kKind) + "): " + report.detail +
                            "; nothing was fetched");
    return report;
}

std::string describe(const host::sandbox::Report& report) {
    return "Landlock ABI " + std::to_string(report.landlock_abi) +
           (report.network ? " (files and TCP)" : " (files only: this kernel has no Landlock TCP rules)") +
           ", seccomp filter on";
}

std::string version_line() {
    std::string line = "vaulthalla-price-bot " + std::string(version());
    if (!commit().empty()) line += " (commit " + std::string(commit()) + ")";
    return line;
}

// The signing key, from PRICE_BOT_SIGNING_PRIVATE_KEY_FD (read once and closed) or the key file, refusing a public key
// file that is not its public half (artifacts it would not verify). Throws ConfigError.
host::OpenSslSigner load_signer(const Settings& settings) {
    if (settings.private_key_fd && settings.private_key_path)
        throw ConfigError("set PRICE_BOT_SIGNING_PRIVATE_KEY_PATH or PRICE_BOT_SIGNING_PRIVATE_KEY_FD, not both");
    std::optional<host::OpenSslSigner> signer;
    std::string source;
    try {
        if (settings.private_key_fd) {
            const std::string& text = *settings.private_key_fd;
            long long fd = 0;
            const bool digits = !text.empty() && text.size() <= 10 &&
                                std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
            if (digits) fd = std::stoll(text);
            if (!digits || fd > INT_MAX)
                throw ConfigError("PRICE_BOT_SIGNING_PRIVATE_KEY_FD must be a file descriptor number, not \"" + text + "\"");
            source = "PRICE_BOT_SIGNING_PRIVATE_KEY_FD";
            signer = host::OpenSslSigner::from_fd(static_cast<int>(fd));
        } else {
            const std::filesystem::path path = settings.private_key();
            std::error_code ec;
            if (!std::filesystem::exists(path, ec))
                throw ConfigError("no signing key at " + path.string() + ": run `vaulthalla-price-bot keygen` first");
            source = path.string();
            signer = host::OpenSslSigner::from_file(path);
        }
    } catch (const host::KeyError& error) {
        throw ConfigError(error.what());
    }
    if (settings.public_key_path) {
        std::string pem;
        try {
            pem = files::read(*settings.public_key_path);
        } catch (const std::system_error& error) {
            throw ConfigError(std::string("PRICE_BOT_SIGNING_PUBLIC_KEY_PATH: ") + error.what());
        }
        if (pem != signer->public_key_pem())
            throw ConfigError(settings.public_key_path->string() + " is not the public half of " + source +
                              "; refusing to publish artifacts it would not verify");
    }
    return std::move(*signer);
}

int refresh_command(const std::vector<std::string>& args, const Settings& settings, std::ostream& out, std::ostream& err,
                    const Services& services) {
    const Options options = parse_options(args, {"--live"}, {"--provider"}, 0);
    if (!options.flags.contains("--live") && !settings.live_enabled) {
        // There is no offline refresh: published rates only ever come from a live fetch.
        err << "refresh fetches the providers' live pricing sources: pass --live or set PRICE_BOT_LIVE=1. To test "
               "parsers offline, use `vaulthalla-price-bot check-sources --fixture-dir tests/fixtures/providers`.\n";
        return 2;
    }
    const auto provider = value(options, "--provider");
    (void)selected_providers(provider);  // an unknown key is a usage error, before anything is fetched
    const sources::Coverage coverage = coverage_of(settings);
    if (provider && !coverage.covers(*provider))
        throw std::invalid_argument("provider '" + *provider + "' is not covered by PRICE_BOT_PROVIDERS");
    const daemon::InstanceLock lock(settings.state_dir);
    const std::filesystem::path scratch = scratch_of(services, settings);
    (void)confine(services, {.read_write = {settings.state_dir, scratch}, .read_only = {}});
    const parse::InProcessParser parser;
    FileStateStore state(settings.state_dir);
    const std::unique_ptr<Transport> transport = services.transport();
    const RefreshReport report =
        refresh({*transport, parser, state, clock_of(services), scratch}, {.provider = provider, .coverage = coverage});
    for (const ProviderRefresh& p : report.providers) {
        if (!p.state_problem.empty()) err << "warning: " << p.state_problem << '\n';
        switch (p.outcome) {
            case RefreshOutcome::manual:
                out << p.provider << ": no public price list; " << p.profile_count << " manual profile(s)\n";
                break;
            case RefreshOutcome::stored:
                out << p.provider << ": stored snapshot " << p.snapshot_sha256.substr(0, 12) << " and " << p.profile_count
                    << " profile(s)\n";
                break;
            case RefreshOutcome::failed:
                out << p.provider << ": refresh failed, latest successful profiles kept: " << p.error << '\n';
                break;
            case RefreshOutcome::stopped:  // only with a stop request, which a hand-run refresh never makes
                out << p.provider << ": not refreshed (stopping)\n";
                break;
        }
    }
    const auto failed = report.failed();
    if (!failed.empty()) {
        out << "Refresh failed for: " << join(failed) << '\n';
        return 1;
    }
    return 0;
}

int publish_command(const std::vector<std::string>& args, const Settings& settings, std::ostream& out, std::ostream& err,
                    const Services& services) {
    const Options options = parse_options(args, {"--release"}, {"--out"}, 0);
    const bool release = options.flags.contains("--release");
    if (release && value(options, "--out")) throw UsageError("pass at most one of --out or --release");
    const std::filesystem::path target = value(options, "--out").value_or(settings.public_dir.string());
    const sources::Coverage coverage = coverage_of(settings);
    const host::OpenSslSigner signer = load_signer(settings);
    const std::string public_pem = signer.public_key_pem();
    const daemon::InstanceLock lock(settings.state_dir);
    const FileStateStore state(settings.state_dir);
    if (release) {
        // Validated against the key's public half before `current` moves.
        const daemon::ReleaseResult result =
            daemon::publish_release(state, signer, host::OpenSslVerifier::from_pem(public_pem), clock_of(services),
                                    settings.public_dir, daemon::kKeptReleases, coverage);
        for (const auto& problem : result.publish.state_problems) err << "warning: " << problem << '\n';
        out << "Published " << result.publish.manifest.profile_count << " profiles as release " << result.name << " in "
            << settings.public_dir.string() << " (current), " << result.pruned.size() << " old release(s) pruned\n";
        return 0;
    }
    const PublishResult result = publish(state, signer, clock_of(services), target, coverage);
    for (const auto& problem : result.state_problems) err << "warning: " << problem << '\n';
    for (const auto& path : result.removed) out << "removed " << path.string() << " (no longer published)\n";
    // What was written must verify with the key consumers pin.
    (void)validate(target, host::OpenSslVerifier::from_pem(public_pem));
    out << "Published " << result.manifest.profile_count << " profiles to " << target.string() << '\n';
    return 0;
}

std::string rates_line(const RatingProfile& profile) {
    std::string rates;
    for (const auto& [key, meter] : profile.meters) {
        rates += (rates.empty() ? "" : ", ") + key + "=";
        rates += meter.tiers.empty() ? std::string("-") : meter.tiers[0].rate.to_string() + "/" + meter.tiers[0].rate_unit;
    }
    return rates;
}

int check_sources_command(const std::vector<std::string>& args, const Settings& settings, std::ostream& out,
                          const Services& services) {
    const Options options = parse_options(args, {"--live"}, {"--provider", "--fixture-dir"}, 0);
    const auto fixture_dir = value(options, "--fixture-dir");
    const bool live = options.flags.contains("--live");
    if (fixture_dir.has_value() == live) throw UsageError("pass exactly one of --live or --fixture-dir");
    const std::vector<std::string> providers = selected_providers(value(options, "--provider"));
    // Confined like refresh: --live reaches the network and writes AWS downloads to the scratch directory; a fixture
    // directory is only read.
    std::filesystem::path scratch;
    if (fixture_dir) {
        std::error_code ec;
        if (!std::filesystem::is_directory(*fixture_dir, ec)) throw ConfigError("no fixture directory " + *fixture_dir);
        (void)confine(services, {.read_write = {}, .read_only = {*fixture_dir}});
    } else {
        scratch = scratch_of(services, settings);
        (void)confine(services, {.read_write = {scratch}, .read_only = {}});
    }
    const parse::InProcessParser parser;
    const Clock& clock = clock_of(services);
    std::unique_ptr<Transport> transport;
    std::vector<std::string> failed;
    for (const std::string& key : providers) {
        const sources::Source& source = *sources::find(key);
        if (source.kind == sources::Kind::manual) continue;
        try {
            std::string payload;
            if (fixture_dir) {
                payload = files::read(std::filesystem::path(*fixture_dir) / source.fixture_name);
            } else {
                if (!transport) transport = services.transport();
                if (source.kind == sources::Kind::aws_offers) {
                    const ParseInputs check{iso_utc(clock.now()), "check", "check"};
                    payload = aws::fetch_bundle(*transport, clock, scratch, iso_utc(clock.now()),
                                                [&](std::string_view, std::string_view snapshot) {
                                                    (void)parser.parse(key, snapshot, check);
                                                });
                } else {
                    payload = sources::fetch_bytes(*transport, clock, source.url, sources::kPageLimits).body;
                }
            }
            const auto profiles = parser.parse(key, payload, {iso_utc(clock.now()), "check", "check"});
            for (const RatingProfile& profile : profiles)
                out << profile.profile_id << " (" << (fixture_dir ? "fixture" : "live") << "): " << rates_line(profile) << '\n';
        } catch (const ParseError& error) {
            failed.push_back(key);
            out << key << ": " << error.describe() << '\n';
        } catch (const sources::FetchError& error) {
            failed.push_back(key);
            out << key << ": " << error.describe() << '\n';
        } catch (const std::exception& error) {
            failed.push_back(key);
            out << key << ": OSError: " << error.what() << '\n';
        }
    }
    if (!failed.empty()) {
        out << "Parse failed for: " << join(failed) << '\n';
        return 1;
    }
    return 0;
}

int validate_command(const std::vector<std::string>& args, const Settings& settings, std::ostream& out, std::ostream& err) {
    const Options options = parse_options(args, {}, {"--public-key", "--bundle"}, 1);
    const auto bundle = value(options, "--bundle");
    if (bundle.has_value() == !options.positional.empty())
        throw UsageError("validate needs either the published directory or --bundle FILE");
    const std::filesystem::path key = value(options, "--public-key").value_or(settings.public_key().string());
    try {
        if (bundle) {
            const ValidationResult result = validate_bundle(read_bundle_file(*bundle), host::OpenSslVerifier::from_file(key));
            out << "Validated bundle " << *bundle << " (" << result.manifest.profile_count << " profiles)\n";
            return 0;
        }
        std::filesystem::path directory = options.positional[0];
        if (directory.filename() == "manifest.json") directory = directory.parent_path();  // the reference's form
        if (directory.empty()) directory = ".";
        const ValidationResult result = validate(directory, host::OpenSslVerifier::from_file(key));
        out << "Validated " << directory.string() << " (" << result.manifest.profile_count << " profiles"
            << (result.bundle ? ", and " + std::string(kBundleFile) : std::string()) << ")\n";
        return 0;
    } catch (const ValidationError& error) {
        err << "validation failed: " << error.what() << '\n';
        return 1;
    }
}

int run_command(const std::vector<std::string>& args, const Settings& settings, std::ostream& err,
                const Services& services) {
    (void)parse_options(args, {}, {}, 0);
    std::chrono::seconds interval = daemon::kDefaultInterval;
    if (!settings.refresh_interval.empty()) {
        const auto parsed = daemon::parse_interval(settings.refresh_interval);
        if (!parsed || *parsed < daemon::kMinInterval || *parsed > daemon::kMaxInterval)
            throw ConfigError("PRICE_BOT_REFRESH_INTERVAL must be seconds or a form like 90m, 24h or 2d, from 15m to 48h, "
                              "not \"" + settings.refresh_interval + "\"");
        interval = *parsed;
    }
    const sources::Coverage coverage = coverage_of(settings);
    // Read once, here: a key delivered through a descriptor is gone from it afterwards.
    const host::OpenSslSigner signer = load_signer(settings);
    const host::OpenSslVerifier verifier = host::OpenSslVerifier::from_pem(signer.public_key_pem());
    const daemon::InstanceLock lock(settings.state_dir);
    const std::filesystem::path scratch = scratch_of(services, settings);
    std::filesystem::create_directories(settings.public_dir);
    // Before the first request or parse, and before any thread starts: the key is read and its descriptor closed,
    // the lock is held and every directory exists.
    const host::sandbox::Report sandbox =
        confine(services, {.read_write = {settings.state_dir, settings.public_dir, scratch}, .read_only = {}});
    err << "sandbox: " << describe(sandbox) << '\n';

    const StopSignal never;
    std::mt19937_64 engine{std::random_device{}()};
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    const parse::InProcessParser parser;
    const daemon::Config config{
        .state_dir = settings.state_dir,
        .public_dir = settings.public_dir,
        .scratch_dir = scratch,
        .interval = interval,
        .keep_releases = daemon::kKeptReleases,
        .coverage = coverage,
        .sandbox = sandbox,
    };
    const daemon::Services daemon_services{
        .transport = services.transport,
        .parser = parser,
        .signer = signer,
        .verifier = verifier,
        .clock = clock_of(services),
        .stop = services.stop != nullptr ? *services.stop : never,
        .random_unit = services.random_unit ? services.random_unit : std::function<double()>([&] { return uniform(engine); }),
        .log = err,
    };
    return daemon::run(config, daemon_services);
}

int keygen_command(const std::vector<std::string>& args, const Settings& settings, std::ostream& out) {
    (void)parse_options(args, {}, {}, 0);
    host::write_new_key_pair(settings.private_key(), settings.public_key());
    out << "Wrote private key " << settings.private_key().string() << " (mode 0600) and public key "
        << settings.public_key().string() << '\n';
    return 0;
}

int contract_command(const std::vector<std::string>& args, std::ostream& out) {
    (void)parse_options(args, {}, {}, 0);
    out << json::dump(contract_document()) << '\n';
    return 0;
}

}  // namespace

json::Value contract_document() {
    json::Value commands = json::Value::array();
    for (const std::string_view name : contract::kCommands) commands.push_back(std::string(name));
    return {
        {"contract", contract::kVersion},
        {"artifact_format", contract::kArtifactFormat},
        {"bundle", contract::kBundleFormat},
        {"version", version()},
        {"commit", commit().empty() ? json::Value(nullptr) : json::Value(std::string(commit()))},
        {"commands", std::move(commands)},
        {"sandbox", std::string(host::sandbox::kKind)},
    };
}

int run(const std::vector<std::string>& args, const Environment& environment, std::ostream& out, std::ostream& err,
        const Services& services) {
    if (args.empty()) {
        err << kUsage;
        return 2;
    }
    const std::string& command = args[0];
    if (command == "--version" || command == "version") {
        out << version_line() << '\n';
        return 0;
    }
    if (command == "--help" || command == "-h" || command == "help") {
        out << kUsage;
        return 0;
    }
    const Settings settings = load_settings(environment);
    // `run` reports what a supervisor needs to tell apart (contract.hpp exit_code); the other commands keep 1 and 2.
    const bool is_run = command == "run";
    try {
        if (is_run) return run_command(args, settings, err, services);
        if (command == "refresh") return refresh_command(args, settings, out, err, services);
        if (command == "publish") return publish_command(args, settings, out, err, services);
        if (command == "check-sources") return check_sources_command(args, settings, out, services);
        if (command == "validate") return validate_command(args, settings, out, err);
        if (command == "keygen") return keygen_command(args, settings, out);
        if (command == "contract") return contract_command(args, out);
        throw UsageError("unknown command " + command);
    } catch (const UsageError& error) {
        err << "error: " << error.what() << "\n\n" << kUsage;
        return is_run ? contract::exit_code::kUsage : 2;
    } catch (const ConfigError& error) {
        err << "error: " << error.what() << '\n';
        return is_run ? contract::exit_code::kConfig : 1;
    } catch (const daemon::LockHeld& error) {
        err << "error: " << error.what() << '\n';
        return is_run ? contract::exit_code::kLockHeld : 1;
    } catch (const CannotConfine& error) {
        err << "error: " << error.what() << '\n';
        return is_run ? contract::exit_code::kCannotConfine : 1;
    } catch (const std::invalid_argument& error) {  // an unknown --provider
        err << "error: " << error.what() << '\n';
        return 2;
    } catch (const std::exception& error) {
        err << "error: " << error.what() << '\n';
        return 1;
    }
}

Environment process_environment() {
    Environment out;
    for (const auto name : kVariables)
        if (const char* value = std::getenv(std::string(name).c_str())) out[std::string(name)] = value;
    return out;
}

}  // namespace vh::pricebot::cli
