// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/cli.hpp"

#include "pricebot/aws_offers.hpp"
#include "pricebot/daemon.hpp"
#include "pricebot/files.hpp"
#include "pricebot/host/openssl_signing.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/publish.hpp"
#include "pricebot/refresh.hpp"
#include "pricebot/sources.hpp"
#include "pricebot/state.hpp"
#include "pricebot/version.hpp"

#include <array>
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
    "  run                                       the hosted daemon: refresh, publish and wait, until SIGTERM or SIGINT\n"
    "  refresh [--live] [--provider KEY]         fetch, parse and store every provider's pricing source\n"
    "  publish [--out DIR | --release]           write the signed artifacts from the stored state (--release: as a new\n"
    "                                            release under PRICE_BOT_PUBLIC_DIR, as the daemon publishes)\n"
    "  check-sources (--live | --fixture-dir DIR) [--provider KEY]\n"
    "                                            parse each source and print the rates read; stores nothing\n"
    "  validate DIR [--public-key PATH]          check a published directory against a public key\n"
    "  keygen                                    write a new Ed25519 signing key pair (never overwrites)\n"
    "  --version                                 print the version\n"
    "\n"
    "environment: PRICE_BOT_STATE_DIR (data/state), PRICE_BOT_PUBLIC_DIR (public/v1),\n"
    "  PRICE_BOT_SIGNING_PRIVATE_KEY_PATH (.secrets/ed25519.key), PRICE_BOT_SIGNING_PUBLIC_KEY_PATH (.secrets/ed25519.pub),\n"
    "  PRICE_BOT_LIVE (1 allows refresh without --live), PRICE_BOT_REFRESH_INTERVAL (run: 24h; 15m to 48h),\n"
    "  TMPDIR (AWS downloads; default <state>/scratch)\n";

constexpr std::array<std::string_view, 7> kVariables{
    "PRICE_BOT_STATE_DIR",     "PRICE_BOT_PUBLIC_DIR",       "PRICE_BOT_SIGNING_PRIVATE_KEY_PATH",
    "PRICE_BOT_SIGNING_PUBLIC_KEY_PATH", "PRICE_BOT_LIVE", "PRICE_BOT_REFRESH_INTERVAL", "TMPDIR"};

class UsageError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct Settings {
    std::filesystem::path state_dir;
    std::filesystem::path public_dir;
    std::filesystem::path private_key;
    std::filesystem::path public_key;
    bool live_enabled{false};
    std::string refresh_interval;
    std::filesystem::path tmpdir;
};

Settings load_settings(const Environment& env) {
    const auto get = [&](std::string_view name, std::string_view fallback) {
        const auto it = env.find(std::string(name));
        return it == env.end() || it->second.empty() ? std::string(fallback) : it->second;
    };
    std::string live = get("PRICE_BOT_LIVE", "0");
    for (char& c : live) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    return {get("PRICE_BOT_STATE_DIR", "data/state"), get("PRICE_BOT_PUBLIC_DIR", "public/v1"),
            get("PRICE_BOT_SIGNING_PRIVATE_KEY_PATH", ".secrets/ed25519.key"),
            get("PRICE_BOT_SIGNING_PUBLIC_KEY_PATH", ".secrets/ed25519.pub"), live == "1" || live == "true" || live == "yes",
            get("PRICE_BOT_REFRESH_INTERVAL", ""), get("TMPDIR", "")};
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

std::string version_line() {
    std::string line = "vaulthalla-price-bot " + std::string(version());
    if (!commit().empty()) line += " (commit " + std::string(commit()) + ")";
    return line;
}

// The signing key, refusing a public key file that is not its public half (artifacts it would not verify). nullopt
// after printing why.
std::optional<host::OpenSslSigner> load_signer(const Settings& settings, std::ostream& err) {
    std::error_code ec;
    if (!std::filesystem::exists(settings.private_key, ec)) {
        err << "no signing key at " << settings.private_key.string() << ": run `vaulthalla-price-bot keygen` first\n";
        return std::nullopt;
    }
    host::OpenSslSigner signer = host::OpenSslSigner::from_file(settings.private_key);
    if (std::filesystem::exists(settings.public_key, ec) && files::read(settings.public_key) != signer.public_key_pem()) {
        err << settings.public_key.string() << " is not the public half of " << settings.private_key.string()
            << "; refusing to publish artifacts it would not verify\n";
        return std::nullopt;
    }
    return signer;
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
    const daemon::InstanceLock lock(settings.state_dir);
    const parse::InProcessParser parser;
    FileStateStore state(settings.state_dir);
    const std::unique_ptr<Transport> transport = services.transport();
    const RefreshReport report =
        refresh({*transport, parser, state, clock_of(services), scratch_of(services, settings)}, {provider});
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
    const auto signer = load_signer(settings, err);
    if (!signer) return 1;
    const std::string public_pem = signer->public_key_pem();
    const daemon::InstanceLock lock(settings.state_dir);
    const FileStateStore state(settings.state_dir);
    if (release) {
        // Validated against the key's public half before `current` moves.
        const daemon::ReleaseResult result = daemon::publish_release(
            state, *signer, host::OpenSslVerifier::from_pem(public_pem), clock_of(services), settings.public_dir);
        for (const auto& problem : result.publish.state_problems) err << "warning: " << problem << '\n';
        out << "Published " << result.publish.manifest.profile_count << " profiles as release " << result.name << " in "
            << settings.public_dir.string() << " (current), " << result.pruned.size() << " old release(s) pruned\n";
        return 0;
    }
    const PublishResult result = publish(state, *signer, clock_of(services), target);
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
                    payload = aws::fetch_bundle(*transport, clock, scratch_of(services, settings), iso_utc(clock.now()),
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
    const Options options = parse_options(args, {}, {"--public-key"}, 1);
    if (options.positional.empty()) throw UsageError("validate needs the published directory");
    std::filesystem::path directory = options.positional[0];
    if (directory.filename() == "manifest.json") directory = directory.parent_path();  // the reference's form
    if (directory.empty()) directory = ".";
    const std::filesystem::path key = value(options, "--public-key").value_or(settings.public_key.string());
    try {
        const ValidationResult result = validate(directory, host::OpenSslVerifier::from_file(key));
        out << "Validated " << directory.string() << " (" << result.manifest.profile_count << " profiles)\n";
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
            throw UsageError("PRICE_BOT_REFRESH_INTERVAL must be seconds or a form like 90m, 24h or 2d, from 15m to 48h, "
                             "not \"" + settings.refresh_interval + "\"");
        interval = *parsed;
    }
    const auto signer = load_signer(settings, err);
    if (!signer) return 1;
    const host::OpenSslVerifier verifier = host::OpenSslVerifier::from_pem(signer->public_key_pem());
    const daemon::InstanceLock lock(settings.state_dir);

    const StopSignal never;
    std::mt19937_64 engine{std::random_device{}()};
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    const parse::InProcessParser parser;
    const daemon::Config config{
        .state_dir = settings.state_dir,
        .public_dir = settings.public_dir,
        .scratch_dir = scratch_of(services, settings),
        .interval = interval,
        .keep_releases = daemon::kKeptReleases,
    };
    const daemon::Services daemon_services{
        .transport = services.transport,
        .parser = parser,
        .signer = *signer,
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
    host::write_new_key_pair(settings.private_key, settings.public_key);
    out << "Wrote private key " << settings.private_key.string() << " (mode 0600) and public key "
        << settings.public_key.string() << '\n';
    return 0;
}

}  // namespace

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
    try {
        if (command == "run") return run_command(args, settings, err, services);
        if (command == "refresh") return refresh_command(args, settings, out, err, services);
        if (command == "publish") return publish_command(args, settings, out, err, services);
        if (command == "check-sources") return check_sources_command(args, settings, out, services);
        if (command == "validate") return validate_command(args, settings, out, err);
        if (command == "keygen") return keygen_command(args, settings, out);
        throw UsageError("unknown command " + command);
    } catch (const UsageError& error) {
        err << "error: " << error.what() << "\n\n" << kUsage;
        return 2;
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
