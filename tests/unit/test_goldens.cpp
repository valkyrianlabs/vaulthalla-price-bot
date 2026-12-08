// Copyright (c) 2026 Valkyrian Labs LLC
//
// Round trip against the Python reference: every committed golden artifact (tests/goldens/regenerate.py) parsed into
// the models and serialized again must come back byte for byte, because the published signatures are over those bytes.
// The catalog bundle, which is not a model, is the reference's files repacked: checked against them separately.
#include "goldens.hpp"
#include "pricebot/json.hpp"
#include "pricebot/models.hpp"
#include "pricebot/publish.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace vh::pricebot {
namespace {

std::vector<std::filesystem::path> golden_artifacts() {
    std::vector<std::filesystem::path> out;
    for (const char* tree : {"artifacts", "sqlite"}) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(test::goldens_dir() / tree)) {
            if (entry.is_regular_file() && entry.path().extension() == ".json" && entry.path().filename() != kBundleFile)
                out.push_back(entry.path());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

TEST(Goldens, TheRepresentativeSetIsPresent) {
    const auto files = golden_artifacts();
    // manifest + the 22 profiles of the published directory (artifacts/) + one profile through the reference's
    // SQLite store (sqlite/).
    EXPECT_EQ(files.size(), 24u);
}

TEST(Goldens, EveryArtifactRoundTripsByteForByte) {
    for (const auto& path : golden_artifacts()) {
        SCOPED_TRACE(path.string());
        const std::string bytes = test::read_file(path);
        const json::Value document = json::parse(bytes);
        // The generic layer alone already reproduces the bytes ...
        EXPECT_EQ(json::artifact_bytes(document), bytes);
        // ... and so do the typed models, which know every field.
        if (document.at("kind") == "vaulthalla.price_manifest") {
            EXPECT_EQ(manifest_bytes(parse_manifest(bytes)), bytes);
        } else {
            EXPECT_EQ(rating_profile_bytes(parse_rating_profile(bytes)), bytes);
        }
    }
}

TEST(Goldens, TheBundleHoldsEveryOtherPublishedFileByteForByte) {
    const std::string bytes = test::read_golden("artifacts/catalog.bundle.json");
    EXPECT_EQ(json::artifact_bytes(json::parse(bytes)), bytes);
    const BundleFiles files = parse_bundle(bytes);
    BundleFiles expected;
    const auto root = test::goldens_dir() / "artifacts";
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        const std::string rel = std::filesystem::relative(entry.path(), root).generic_string();
        if (entry.is_regular_file() && rel != kBundleFile && rel != kPublicKeyFile) expected[rel] = test::read_file(entry.path());
    }
    EXPECT_EQ(files.size(), 46u);  // the manifest, 22 profiles and a signature for each
    EXPECT_TRUE(files == expected);
    EXPECT_EQ(bundle_bytes(files), bytes);
}

TEST(Goldens, HashBytesBlankOnlyTheIntegrityReferences) {
    // integrity.content_sha256 is the sha256 of these bytes; only the two integrity strings differ from the file.
    const std::string bytes = test::read_golden("artifacts/profiles/backblaze-b2/global/standard.json");
    const RatingProfile profile = parse_rating_profile(bytes);
    std::string expected = bytes;
    for (const std::string& field : {profile.integrity.content_sha256, profile.integrity.signature_ref}) {
        const auto at = expected.find("\"" + field + "\"");
        ASSERT_NE(at, std::string::npos);
        expected.replace(at + 1, field.size(), "");
    }
    EXPECT_EQ(rating_profile_hash_bytes(profile), expected);
}

}  // namespace
}  // namespace vh::pricebot
