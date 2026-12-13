// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/clock.hpp"
#include "pricebot/models.hpp"
#include "pricebot/signing.hpp"
#include "pricebot/sources.hpp"
#include "pricebot/state.hpp"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// `publish` and `validate` (price_bot/publish/artifacts.py: publish_catalog, validate_manifest; freshness.py).
//
// The published directory:
//   manifest.json, manifest.json.sig
//   profiles/<provider>/<region>/<storage class>.json and .json.sig, one per profile
//   public-key.pem (the signing key's public half, as `mirror-artifacts --include-public-key` names it)
//   catalog.bundle.json (every file above but public-key.pem, in one file: see "Catalog bundle" below)
// Every file the reference writes is byte for byte the same for the same state and clock, signatures included,
// except two parts the server never reads (vaulthalla-server#547): catalog/full.json.zst (and the manifest's
// full_catalog) and schemas/ (and the manifest's schemas).
namespace vh::pricebot {

// freshness.py ARTIFACT_TTL: every profile and manifest entry expires 72 hours after the publish that wrote it. The bot
// publishes daily, so two missed or failed runs still leave consumers with unexpired artifacts.
inline constexpr std::chrono::hours kArtifactTtl{72};

class PublishError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct PublishResult {
    Manifest manifest;
    std::vector<std::string> state_problems;  // state files that were unusable and ignored (as if never fetched)
    std::vector<std::filesystem::path> removed;  // profile files of an earlier publish no longer listed
};

// ╭────────────────────────────── CATALOG BUNDLE ──────────────────────────────╮
//
// catalog.bundle.json carries the signed files of one publish in a single download (GET /v1/catalog.bundle.json), so a
// consumer fetches the same thing whatever providers it uses and a relay forwards one file of original bytes:
//
//   {"files": {"manifest.json": "<exact bytes>", "manifest.json.sig": "<exact bytes>",
//              "profiles/<provider>/<region>/<class>.json": "<exact bytes>", "...json.sig": "<exact bytes>", ...},
//    "kind": "vaulthalla.price_catalog_bundle", "schema_version": "1.0"}
//
// Every published file except public-key.pem and the bundle itself, keyed by its path in the release directory, the
// value its exact bytes as a JSON string (all of them are UTF-8 text); written with the stable JSON writer (keys sorted,
// one trailing newline). The bundle is a container, not a trust object: it has no signature of its own. A consumer
// unpacks it and verifies the files exactly as it verifies them one by one (validate_bundle).
inline constexpr std::string_view kBundleFile = "catalog.bundle.json";
inline constexpr std::string_view kBundleKind = "vaulthalla.price_catalog_bundle";
inline constexpr std::string_view kBundleSchemaVersion = "1.0";
inline constexpr std::string_view kPublicKeyFile = "public-key.pem";
// Neither written nor read past this size. The full catalog is about 0.2 MiB.
inline constexpr std::size_t kMaxBundleBytes = 16u * 1024 * 1024;

// Relative path -> exact bytes.
using BundleFiles = std::map<std::string, std::string>;

// The bundle's bytes. Throws PublishError for a file that is not UTF-8 or a bundle over kMaxBundleBytes.
[[nodiscard]] std::string bundle_bytes(const BundleFiles& files);

// The files in a bundle: its shape (exactly kind, schema_version and files; every value a string; every key a plain
// relative path other than the bundle and public-key.pem) and size. Verifies nothing. Throws ValidationError.
[[nodiscard]] BundleFiles parse_bundle(std::string_view bytes);

// ╭────────────────────────────────── PUBLISH ─────────────────────────────────╮

// The profiles a publish ships, from the state store: per provider (in the reference's order) its latest successful
// profiles, each live one marked with the provider's latest attempt (apply_fetch_status) and its integrity finalized.
// Providers `coverage` leaves out are skipped (their state stays as it is). Sorted by profile_id.
[[nodiscard]] std::vector<RatingProfile> publishable_profiles(const StateStore& state, std::vector<std::string>* problems = nullptr,
                                                              const sources::Coverage& coverage = {});

// publish_catalog over `profiles`. Refuses (PublishError) an empty list, any profile whose source_mode is not live or
// manual, and a bundle that would exceed kMaxBundleBytes, before writing anything. Each file is written atomically:
// profiles first, then public-key.pem, the manifest and its signature, and the bundle last; profile files under
// profiles/ that the new manifest does not list are removed.
PublishResult publish_profiles(std::vector<RatingProfile> profiles, const Signer& signer, const Clock& clock,
                               const std::filesystem::path& out, const Signer* profile_signer = nullptr);

// publishable_profiles + publish_profiles.
PublishResult publish(const StateStore& state, const Signer& signer, const Clock& clock, const std::filesystem::path& out,
                      const sources::Coverage& coverage = {}, const Signer* profile_signer = nullptr);

class ValidationError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct ValidationResult {
    Manifest manifest;
    bool bundle{false};  // validate(directory): a catalog.bundle.json was present and checked
};

// validate_manifest over a published directory, against `verifier` (the public key the caller trusts, never the
// directory's own public-key.pem): the manifest's signature and integrity hash; for every listed profile a safe
// relative path, its sha256, its signature, that it reads as a rating profile matching its manifest entry, and its
// integrity hash; profile_count. When catalog.bundle.json is present it must hold exactly the artifact files on disk
// (manifest.json, manifest.json.sig and every file under profiles/), byte for byte, and nothing the manifest does not
// list. Throws ValidationError naming the first problem.
ValidationResult validate(const std::filesystem::path& directory, const Verifier& verifier);

// The same checks over a bundle on its own: the manifest's signature, every listed profile's sha256 and signature, no
// listed file missing and no file the manifest does not list. Throws ValidationError.
ValidationResult validate_bundle(std::string_view bytes, const Verifier& verifier);

// A bundle file's bytes, refusing (ValidationError) one over kMaxBundleBytes without reading past the cap.
[[nodiscard]] std::string read_bundle_file(const std::filesystem::path& path);

// _profile_relpath: profiles/<provider>/<region>/<class>.json, each part with "/" and " " replaced by "-" and lowercased.
// Throws PublishError for a part that would not be a plain path component.
[[nodiscard]] std::string profile_relpath(const RatingProfile& profile);

}  // namespace vh::pricebot
