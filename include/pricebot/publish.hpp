// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/clock.hpp"
#include "pricebot/models.hpp"
#include "pricebot/signing.hpp"
#include "pricebot/state.hpp"

#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

// `publish` and `validate` (price_bot/publish/artifacts.py: publish_catalog, validate_manifest; freshness.py).
//
// The published directory:
//   manifest.json, manifest.json.sig
//   profiles/<provider>/<region>/<storage class>.json and .json.sig, one per profile
//   public-key.pem (the signing key's public half, as `mirror-artifacts --include-public-key` names it)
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

// The profiles a publish ships, from the state store: per provider (in the reference's order) its latest successful
// profiles, each live one marked with the provider's latest attempt (apply_fetch_status) and its integrity finalized.
// Sorted by profile_id.
[[nodiscard]] std::vector<RatingProfile> publishable_profiles(const StateStore& state, std::vector<std::string>* problems = nullptr);

// publish_catalog over `profiles`. Refuses (PublishError) an empty list and any profile whose source_mode is not live
// or manual. Each file is written atomically, profiles first and the manifest last; profile files under profiles/ that
// the new manifest does not list are removed.
PublishResult publish_profiles(std::vector<RatingProfile> profiles, const Signer& signer, const Clock& clock,
                               const std::filesystem::path& out);

// publishable_profiles + publish_profiles.
PublishResult publish(const StateStore& state, const Signer& signer, const Clock& clock, const std::filesystem::path& out);

class ValidationError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct ValidationResult {
    Manifest manifest;
};

// validate_manifest over a published directory, against `verifier` (the public key the caller trusts, never the
// directory's own public-key.pem): the manifest's signature and integrity hash; for every listed profile a safe
// relative path, its sha256, its signature, that it reads as a rating profile matching its manifest entry, and its
// integrity hash; profile_count. Throws ValidationError naming the first problem.
ValidationResult validate(const std::filesystem::path& directory, const Verifier& verifier);

// _profile_relpath: profiles/<provider>/<region>/<class>.json, each part with "/" and " " replaced by "-" and lowercased.
// Throws PublishError for a part that would not be a plain path component.
[[nodiscard]] std::string profile_relpath(const RatingProfile& profile);

}  // namespace vh::pricebot
