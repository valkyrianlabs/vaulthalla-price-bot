// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/publish.hpp"

#include "pricebot/digest.hpp"
#include "pricebot/files.hpp"
#include "pricebot/sources.hpp"

#include <algorithm>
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

std::vector<RatingProfile> publishable_profiles(const StateStore& state, std::vector<std::string>* problems) {
    std::vector<RatingProfile> out;
    for (const sources::Source& source : sources::all()) {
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
                               const std::filesystem::path& out) {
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

    PublishResult result;
    std::filesystem::create_directories(out / "profiles");
    std::set<std::string> written;
    for (RatingProfile& profile : profiles) {
        const std::string rel = profile_relpath(profile);
        if (!written.insert(rel).second) throw PublishError("two profiles publish to " + rel);
        written.insert(rel + ".sig");
        profile.expires_at = expires_at;
        profile.integrity.signature_ref = rel + ".sig";
        profile.integrity.content_sha256 = sha256_hex(rating_profile_hash_bytes(profile));
        const std::string payload = rating_profile_bytes(profile);
        const auto target = out / rel;
        std::filesystem::create_directories(target.parent_path());
        files::write_atomic(target, payload);
        files::write_atomic(out / (rel + ".sig"), signature_file_bytes(signer.sign(payload)));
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
    }

    Manifest& manifest = result.manifest;
    manifest.catalog_version = catalog_version;
    manifest.generated_at = generated_at;
    manifest.profile_count = static_cast<std::int64_t>(manifest.profiles.size());
    manifest.integrity.content_sha256 = sha256_hex(manifest_bytes(manifest));
    manifest.integrity.signature_ref = "manifest.json.sig";
    const std::string manifest_payload = manifest_bytes(manifest);

    files::write_atomic(out / "public-key.pem", signer.public_key_pem());
    files::write_atomic(out / "manifest.json", manifest_payload);
    files::write_atomic(out / "manifest.json.sig", signature_file_bytes(signer.sign(manifest_payload)));
    remove_stale_profiles(out, written, result.removed);
    return result;
}

PublishResult publish(const StateStore& state, const Signer& signer, const Clock& clock, const std::filesystem::path& out) {
    std::vector<std::string> problems;
    std::vector<RatingProfile> profiles = publishable_profiles(state, &problems);
    PublishResult result = publish_profiles(std::move(profiles), signer, clock, out);
    result.state_problems = std::move(problems);
    return result;
}

ValidationResult validate(const std::filesystem::path& directory, const Verifier& verifier) {
    const auto read = [&](const std::string& rel) {
        try {
            return files::read(directory / rel);
        } catch (const std::system_error& error) {
            throw ValidationError(rel + ": " + error.what());
        }
    };
    const auto check_signature = [&](const std::string& rel, const std::string& payload, const std::string& sig_rel) {
        const auto signature = read_signature_file(read(sig_rel));
        if (!signature) throw ValidationError(sig_rel + ": not a detached Ed25519 signature (base64 of 64 bytes)");
        if (!verifier.verify(payload, *signature)) throw ValidationError(rel + ": signature verification failed");
    };

    const std::string manifest_payload = read("manifest.json");
    check_signature("manifest.json", manifest_payload, "manifest.json.sig");
    ValidationResult result;
    try {
        result.manifest = parse_manifest(manifest_payload);
    } catch (const std::exception& error) {
        throw ValidationError(std::string("manifest.json: ") + error.what());
    }
    const Manifest& manifest = result.manifest;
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
        check_signature(ref.href, payload, ref.signature);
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

}  // namespace vh::pricebot
