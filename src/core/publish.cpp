// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/publish.hpp"

#include "pricebot/digest.hpp"
#include "pricebot/files.hpp"
#include "pricebot/json.hpp"
#include "pricebot/sources.hpp"

#include <algorithm>
#include <cerrno>
#include <functional>
#include <set>
#include <system_error>

namespace vh::pricebot {

namespace {

void finalize_integrity(RatingProfile& profile) {
    profile.integrity.signature_ref.clear();
    profile.integrity.content_sha256 = sha256_hex(rating_profile_hash_bytes(profile));
}

// freshness.py stale_note.
std::string stale_note(const RatingProfile& profile, const std::string& failing_since) {
    return profile.provider.display_name + " price source has failed to refresh since " + failing_since +
           "; these rates are from the latest successful fetch at " +
           profile.provenance.retrieved_at.value_or("an unknown time") + " and current prices may differ";
}

// freshness.py apply_fetch_status.
void apply_fetch_status(RatingProfile& profile, const std::optional<LatestAttempt>& status) {
    if (!status) return;
    profile.provenance.latest_attempt = *status;
    if (status->status == AttemptStatus::failed) {
        const std::string note = stale_note(profile, status->failing_since.value_or(""));
        auto& unknowns = profile.confidence.unknowns;
        if (std::find(unknowns.begin(), unknowns.end(), note) == unknowns.end()) unknowns.insert(unknowns.begin(), note);
    }
}

std::string safe_part(std::string_view value) {
    std::string out;
    for (const char c : value) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '/' || c == ' ')
            out += '-';
        else if (c >= 'A' && c <= 'Z')
            out += static_cast<char>(c - 'A' + 'a');
        else if (byte < 0x21 || byte > 0x7e || c == '\\')
            throw PublishError("cannot publish a profile whose path part \"" + std::string(value) +
                               "\" holds a character outside printable ASCII");
        else
            out += c;
    }
    if (out.empty() || out == "." || out == "..") throw PublishError("cannot publish a profile with path part \"" + out + "\"");
    return out;
}

// A manifest path: relative, plain components, no backslashes.
bool safe_relative(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.find('\\') != std::string_view::npos) return false;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string_view part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        for (const char c : part)
            if (static_cast<unsigned char>(c) < 0x20) return false;
        start = end + 1;
    }
    return true;
}

std::string python_list_repr(const std::vector<std::string>& items) {
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) out += (i ? ", '" : "'") + items[i] + "'";
    return out + "]";
}

void remove_stale_profiles(const std::filesystem::path& out, const std::set<std::string>& written,
                           std::vector<std::filesystem::path>& removed) {
    const auto root = out / "profiles";
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) return;
    std::vector<std::filesystem::path> stale;
    std::vector<std::filesystem::path> directories;
    for (auto it = std::filesystem::recursive_directory_iterator(root); it != std::filesystem::recursive_directory_iterator(); ++it) {
        if (it->is_directory()) {
            directories.push_back(it->path());
            continue;
        }
        const std::string name = it->path().filename().string();
        if (!name.ends_with(".json") && !name.ends_with(".json.sig")) continue;
        const std::string rel = std::filesystem::relative(it->path(), out).generic_string();
        if (!written.contains(rel)) stale.push_back(it->path());
    }
    for (const auto& path : stale) {
        std::filesystem::remove(path);
        removed.push_back(path);
    }
    // Deepest first, and only empty ones.
    std::sort(directories.begin(), directories.end(), [](const auto& a, const auto& b) { return a.string() > b.string(); });
    for (const auto& directory : directories)
        if (std::filesystem::is_empty(directory, ec)) std::filesystem::remove(directory, ec);
}

}  // namespace

std::string profile_relpath(const RatingProfile& profile) {
    return "profiles/" + safe_part(profile.provider.id) + "/" + safe_part(profile.scope.region) + "/" +
           safe_part(profile.scope.storage_class) + ".json";
}

std::string bundle_bytes(const BundleFiles& files) {
    json::Value contents = json::Value::object();
    for (const auto& [rel, bytes] : files) contents[rel] = bytes;
    const json::Value document = {
        {"kind", kBundleKind},
        {"schema_version", kBundleSchemaVersion},
        {"files", std::move(contents)},
    };
    std::string out;
    try {
        out = json::artifact_bytes(document);
    } catch (const json::JsonError& error) {
        throw PublishError(std::string("cannot write ") + std::string(kBundleFile) + ": " + error.what());
    }
    if (out.size() > kMaxBundleBytes)
        throw PublishError(std::string(kBundleFile) + " would be " + std::to_string(out.size()) + " bytes, over the " +
                           std::to_string(kMaxBundleBytes) + "-byte limit");
    return out;
}

BundleFiles parse_bundle(std::string_view bytes) {
    const std::string name(kBundleFile);
    if (bytes.size() > kMaxBundleBytes)
        throw ValidationError(name + ": larger than " + std::to_string(kMaxBundleBytes) + " bytes");
    json::Value document;
    try {
        document = json::parse(bytes);
    } catch (const json::JsonError& error) {
        throw ValidationError(name + ": " + error.what());
    }
    if (!document.is_object() || document.size() != 3 || !document.contains("kind") || !document.contains("schema_version") ||
        !document.contains("files"))
        throw ValidationError(name + ": expected an object with exactly kind, schema_version and files");
    if (const json::Value& kind = document.at("kind"); !kind.is_string() || kind.get<std::string>() != kBundleKind)
        throw ValidationError(name + ": kind is not \"" + std::string(kBundleKind) + "\"");
    if (const json::Value& version = document.at("schema_version");
        !version.is_string() || version.get<std::string>() != kBundleSchemaVersion)
        throw ValidationError(name + ": schema_version is not \"" + std::string(kBundleSchemaVersion) + "\"");
    const json::Value& contents = document.at("files");
    if (!contents.is_object()) throw ValidationError(name + ": files is not an object");
    BundleFiles out;
    for (auto it = contents.begin(); it != contents.end(); ++it) {
        const std::string& rel = it.key();
        if (!safe_relative(rel) || rel == kBundleFile || rel == kPublicKeyFile)
            throw ValidationError(name + ": unexpected path \"" + rel + "\"");
        if (!it.value().is_string()) throw ValidationError(name + ": " + rel + " is not a string");
        out.emplace(rel, it.value().get<std::string>());
    }
    return out;
}

std::vector<RatingProfile> publishable_profiles(const StateStore& state, std::vector<std::string>* problems,
                                                const sources::Coverage& coverage) {
    std::vector<RatingProfile> out;
    for (const sources::Source& source : sources::all()) {
        if (!coverage.covers(source.provider)) continue;
        StateLoad load = state.load(source.provider);
        if (!load.problem.empty() && problems != nullptr) problems->push_back(load.problem);
        if (!load.state) continue;
        for (RatingProfile profile : load.state->profiles) {
            if (profile.provenance.source_mode == SourceMode::live) apply_fetch_status(profile, load.state->latest_attempt);
            finalize_integrity(profile);
            out.push_back(std::move(profile));
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.profile_id < b.profile_id; });
    return out;
}

PublishResult publish_profiles(std::vector<RatingProfile> profiles, const Signer& signer, const Clock& clock,
                               const std::filesystem::path& out, const Signer* profile_signer) {
    std::stable_sort(profiles.begin(), profiles.end(), [](const auto& a, const auto& b) { return a.profile_id < b.profile_id; });
    if (profiles.empty()) throw PublishError("No profiles found. Run refresh --live first.");
    std::vector<std::string> not_fetched;
    for (const RatingProfile& profile : profiles) {
        const auto mode = profile.provenance.source_mode;
        if (mode != SourceMode::live && mode != SourceMode::manual) not_fetched.push_back(profile.profile_id);
    }
    // Rates are published only as read from a live fetch of the provider's source.
    if (!not_fetched.empty())
        throw PublishError("Refusing to publish profiles not read from a live fetch: " + python_list_repr(not_fetched));

    std::string catalog_version;
    for (const RatingProfile& profile : profiles) catalog_version = std::max(catalog_version, profile.catalog_version);
    const Seconds now = clock.now();
    const std::string generated_at = iso_utc(now);
    const std::string expires_at = iso_utc(now + kArtifactTtl);

    // Everything is signed and serialized first, so a refusal (the bundle's size) leaves the directory untouched.
    PublishResult result;
    BundleFiles artifacts;
    std::set<std::string> written;
    for (RatingProfile& profile : profiles) {
        const std::string rel = profile_relpath(profile);
        if (!written.insert(rel).second) throw PublishError("two profiles publish to " + rel);
        written.insert(rel + ".sig");
        profile.expires_at = expires_at;
        profile.integrity.signature_ref = rel + ".sig";
        profile.integrity.content_sha256 = sha256_hex(rating_profile_hash_bytes(profile));
        std::string payload = rating_profile_bytes(profile);
        result.manifest.profiles.push_back(ManifestProfileRef{
            .profile_id = profile.profile_id,
            .provider = profile.provider.id,
            .region = profile.scope.region,
            .storage_class = profile.scope.storage_class,
            .currency = profile.scope.currency,
            .href = rel,
            .sha256 = sha256_hex(payload),
            .signature = rel + ".sig",
            .confidence_level = profile.confidence.level,
            .effective_at = profile.effective_at,
            .expires_at = profile.expires_at,
        });
        artifacts[rel + ".sig"] = signature_file_bytes((profile_signer ? *profile_signer : signer).sign(payload));
        artifacts[rel] = std::move(payload);
    }

    Manifest& manifest = result.manifest;
    manifest.catalog_version = catalog_version;
    manifest.generated_at = generated_at;
    if (profile_signer) manifest.profile_signing_key = profile_signer->public_key_pem();
    manifest.profile_count = static_cast<std::int64_t>(manifest.profiles.size());
    manifest.integrity.content_sha256 = sha256_hex(manifest_bytes(manifest));
    manifest.integrity.signature_ref = "manifest.json.sig";
    const std::string manifest_payload = manifest_bytes(manifest);
    artifacts["manifest.json"] = manifest_payload;
    artifacts["manifest.json.sig"] = signature_file_bytes(signer.sign(manifest_payload));
    const std::string bundle = bundle_bytes(artifacts);

    std::filesystem::create_directories(out / "profiles");
    for (const auto& [rel, bytes] : artifacts) {
        if (!rel.starts_with("profiles/")) continue;
        const auto target = out / rel;
        std::filesystem::create_directories(target.parent_path());
        files::write_atomic(target, bytes);
    }
    files::write_atomic(out / kPublicKeyFile, signer.public_key_pem());
    files::write_atomic(out / "manifest.json", artifacts.at("manifest.json"));
    files::write_atomic(out / "manifest.json.sig", artifacts.at("manifest.json.sig"));
    files::write_atomic(out / kBundleFile, bundle);
    remove_stale_profiles(out, written, result.removed);
    return result;
}

PublishResult publish(const StateStore& state, const Signer& signer, const Clock& clock, const std::filesystem::path& out,
                      const sources::Coverage& coverage, const Signer* profile_signer) {
    std::vector<std::string> problems;
    std::vector<RatingProfile> profiles = publishable_profiles(state, &problems, coverage);
    PublishResult result = publish_profiles(std::move(profiles), signer, clock, out, profile_signer);
    result.state_problems = std::move(problems);
    return result;
}

namespace {

using Reader = std::function<std::string(const std::string& rel)>;

// validate_manifest over files read through `read`, which throws ValidationError for a file it cannot supply.
ValidationResult validate_files(const Reader& read, const Verifier& verifier) {
    const auto check_signature = [&](const Verifier& key, const std::string& rel, const std::string& payload, const std::string& sig_rel) {
        const auto signature = read_signature_file(read(sig_rel));
        if (!signature) throw ValidationError(sig_rel + ": not a detached Ed25519 signature (base64 of 64 bytes)");
        if (!key.verify(payload, *signature)) throw ValidationError(rel + ": signature verification failed");
    };

    const std::string manifest_payload = read("manifest.json");
    check_signature(verifier, "manifest.json", manifest_payload, "manifest.json.sig");
    ValidationResult result;
    try {
        result.manifest = parse_manifest(manifest_payload);
    } catch (const std::exception& error) {
        throw ValidationError(std::string("manifest.json: ") + error.what());
    }
    const Manifest& manifest = result.manifest;
    std::unique_ptr<Verifier> profile_key;
    if (manifest.profile_signing_key) {
        profile_key = verifier.profile_verifier(*manifest.profile_signing_key);
        if (!profile_key) throw ValidationError("manifest.json: invalid profile signing key");
    }
    if (manifest.integrity.signature_ref != "manifest.json.sig")
        throw ValidationError("manifest.json: integrity.signature_ref is not manifest.json.sig");
    if (manifest.integrity.content_sha256 != sha256_hex(manifest_hash_bytes(manifest)))
        throw ValidationError("manifest.json: integrity.content_sha256 does not match its content");
    if (manifest.profile_count != static_cast<std::int64_t>(manifest.profiles.size()))
        throw ValidationError("manifest.json: profile_count does not match the profiles listed");

    std::set<std::string> seen;
    for (const ManifestProfileRef& ref : manifest.profiles) {
        if (!safe_relative(ref.href) || !safe_relative(ref.signature))
            throw ValidationError("manifest.json: unsafe path for " + ref.profile_id);
        if (!seen.insert(ref.href).second) throw ValidationError("manifest.json: " + ref.href + " is listed twice");
        const std::string payload = read(ref.href);
        if (sha256_hex(payload) != ref.sha256) throw ValidationError("Profile hash mismatch for " + ref.href);
        check_signature(profile_key ? *profile_key : verifier, ref.href, payload, ref.signature);
        RatingProfile profile;
        try {
            profile = parse_rating_profile(payload);
        } catch (const std::exception& error) {
            throw ValidationError(ref.href + ": " + error.what());
        }
        if (profile.profile_id != ref.profile_id || profile.provider.id != ref.provider || profile.scope.region != ref.region ||
            profile.scope.storage_class != ref.storage_class || profile.scope.currency != ref.currency ||
            profile.effective_at != ref.effective_at || profile.expires_at != ref.expires_at ||
            profile.confidence.level != ref.confidence_level)
            throw ValidationError(ref.href + ": does not match its manifest entry");
        if (profile.integrity.content_sha256 != sha256_hex(rating_profile_hash_bytes(profile)))
            throw ValidationError(ref.href + ": integrity.content_sha256 does not match its content");
    }
    return result;
}

// No file in `files` that the manifest does not list.
void check_only_listed(const BundleFiles& files, const Manifest& manifest) {
    std::set<std::string> listed{"manifest.json", "manifest.json.sig"};
    for (const ManifestProfileRef& ref : manifest.profiles) {
        listed.insert(ref.href);
        listed.insert(ref.signature);
    }
    for (const auto& [rel, bytes] : files)
        if (!listed.contains(rel))
            throw ValidationError(std::string(kBundleFile) + ": " + rel + " is not listed in the manifest");
}

// The artifact files a bundle must hold: manifest.json, manifest.json.sig and every file under profiles/. Anything
// under profiles/ that is neither a directory nor a regular file is refused.
BundleFiles artifact_files_on_disk(const std::filesystem::path& directory) {
    BundleFiles out;
    for (const char* rel : {"manifest.json", "manifest.json.sig"}) out[rel] = files::read(directory / rel);
    const auto root = directory / "profiles";
    std::error_code ec;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(root, ec))) return out;
    for (auto it = std::filesystem::recursive_directory_iterator(root); it != std::filesystem::recursive_directory_iterator(); ++it) {
        const std::string rel = std::filesystem::relative(it->path(), directory).generic_string();
        const auto status = it->symlink_status();
        if (std::filesystem::is_directory(status)) continue;
        if (!std::filesystem::is_regular_file(status))
            throw ValidationError(rel + ": not a regular file (a published directory holds no links or devices)");
        out[rel] = files::read(it->path());
    }
    return out;
}

}  // namespace

ValidationResult validate(const std::filesystem::path& directory, const Verifier& verifier) {
    const Reader read = [&](const std::string& rel) {
        try {
            return files::read(directory / rel);
        } catch (const std::system_error& error) {
            throw ValidationError(rel + ": " + error.what());
        }
    };
    ValidationResult result = validate_files(read, verifier);

    const auto bundle_path = directory / kBundleFile;
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::symlink_status(bundle_path, ec))) return result;
    const BundleFiles bundled = parse_bundle(read_bundle_file(bundle_path));
    BundleFiles on_disk;
    try {
        on_disk = artifact_files_on_disk(directory);
    } catch (const std::system_error& error) {
        throw ValidationError(error.what());
    }
    const std::string name(kBundleFile);
    for (const auto& [rel, bytes] : on_disk) {
        const auto it = bundled.find(rel);
        if (it == bundled.end()) throw ValidationError(name + ": does not hold " + rel);
        if (it->second != bytes) throw ValidationError(name + ": " + rel + " differs from the file on disk");
    }
    for (const auto& [rel, bytes] : bundled)
        if (!on_disk.contains(rel)) throw ValidationError(name + ": holds " + rel + ", which is not on disk");
    check_only_listed(bundled, result.manifest);
    result.bundle = true;
    return result;
}

ValidationResult validate_bundle(std::string_view bytes, const Verifier& verifier) {
    const BundleFiles bundled = parse_bundle(bytes);
    const Reader read = [&](const std::string& rel) {
        const auto it = bundled.find(rel);
        if (it == bundled.end()) throw ValidationError(std::string(kBundleFile) + ": does not hold " + rel);
        return it->second;
    };
    ValidationResult result = validate_files(read, verifier);
    check_only_listed(bundled, result.manifest);
    result.bundle = true;
    return result;
}

std::string read_bundle_file(const std::filesystem::path& path) {
    try {
        return files::read(path, kMaxBundleBytes);
    } catch (const std::system_error& error) {
        if (error.code().value() == EFBIG)
            throw ValidationError(path.string() + ": larger than " + std::to_string(kMaxBundleBytes) + " bytes");
        throw ValidationError(error.what());
    }
}

}  // namespace vh::pricebot
