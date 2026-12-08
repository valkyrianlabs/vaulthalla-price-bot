// Copyright (c) 2026 Valkyrian Labs LLC
//
// Ed25519 through OpenSSL against the reference: the Python signer's signatures with the fixed TEST key
// (signing-vectors.json, tests/goldens/regenerate.py) must come out identical, the public key PEM must be the one the
// reference wrote, and keygen must never overwrite a key.
#include "p2_support.hpp"
#include "pricebot/files.hpp"
#include "pricebot/host/openssl_signing.hpp"
#include "parse_support.hpp"
#include "pricebot/digest.hpp"

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <gtest/gtest.h>

#include <sys/stat.h>

namespace vh::pricebot {
namespace {

using host::KeyError;
using host::OpenSslSigner;
using host::OpenSslVerifier;
using test::TempDir;

TEST(Signing, ReproducesThePythonSignerByteForByte) {
    const OpenSslSigner signer = OpenSslSigner::from_file(test::test_private_key());
    const OpenSslVerifier verifier = OpenSslVerifier::from_file(test::test_public_key());
    const json::Value vectors = json::parse(test::read_golden("signing-vectors.json"));
    ASSERT_EQ(vectors.size(), 4u);
    for (const json::Value& vector : vectors) {
        const std::string message = test::from_hex(vector.at("message_hex").get<std::string>());
        const std::string expected = vector.at("signature").get<std::string>();
        const std::string signature = signer.sign(message);
        EXPECT_EQ(base64_encode(signature), expected) << message.size();
        EXPECT_TRUE(verifier.verify(message, signature));
        EXPECT_FALSE(verifier.verify(message + "x", signature));
    }
}

TEST(Signing, ThePublicKeyPemIsTheReferences) {
    const OpenSslSigner signer = OpenSslSigner::from_file(test::test_private_key());
    EXPECT_EQ(signer.public_key_pem(), test::read_file(test::test_public_key()));
}

TEST(Signing, AnotherKeysSignatureDoesNotVerify) {
    const host::KeyPairPem other = host::generate_key_pair();
    const OpenSslSigner signer = OpenSslSigner::from_pem(other.private_key);
    const OpenSslVerifier verifier = OpenSslVerifier::from_file(test::test_public_key());
    EXPECT_FALSE(verifier.verify("message", signer.sign("message")));
    EXPECT_TRUE(OpenSslVerifier::from_pem(other.public_key).verify("message", signer.sign("message")));
    EXPECT_FALSE(verifier.verify("message", "short"));
}

TEST(Signing, RefusesWhatIsNotAnEd25519Pem) {
    EXPECT_THROW((void)OpenSslSigner::from_pem("not a key"), KeyError);
    EXPECT_THROW((void)OpenSslSigner::from_pem(test::read_file(test::test_public_key())), KeyError);
    EXPECT_THROW((void)OpenSslVerifier::from_pem(test::read_file(test::test_private_key())), KeyError);
    // A P-256 key in the same PKCS#8 PEM form.
    EVP_PKEY* ec = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
    ASSERT_NE(ec, nullptr);
    BIO* bio = BIO_new(BIO_s_mem());
    ASSERT_EQ(PEM_write_bio_PrivateKey(bio, ec, nullptr, nullptr, 0, nullptr, nullptr), 1);
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio, &data);
    const std::string ec_key(data, static_cast<std::size_t>(size));
    BIO_free(bio);
    EVP_PKEY_free(ec);
    try {
        (void)OpenSslSigner::from_pem(ec_key);
        FAIL() << "accepted a P-256 key";
    } catch (const KeyError& error) {
        EXPECT_NE(std::string(error.what()).find("not an Ed25519 key"), std::string::npos) << error.what();
    }
    EXPECT_THROW((void)OpenSslSigner::from_file("/nonexistent/key"), KeyError);
}

mode_t mode_of(const std::filesystem::path& path) {
    struct stat st{};
    EXPECT_EQ(::stat(path.c_str(), &st), 0);
    return st.st_mode & 07777;
}

TEST(Keygen, WritesAPrivateKeyOnlyTheOwnerCanReadAndNeverOverwrites) {
    TempDir dir;
    test::Bot bot(dir);
    bot.environment["PRICE_BOT_SIGNING_PRIVATE_KEY_PATH"] = (dir / "secrets/ed25519.key").string();
    bot.environment["PRICE_BOT_SIGNING_PUBLIC_KEY_PATH"] = (dir / "secrets/ed25519.pub").string();
    const auto made = bot.run({"keygen"});
    ASSERT_EQ(made.code, 0) << made.err;
    EXPECT_EQ(static_cast<unsigned>(mode_of(dir / "secrets/ed25519.key")), 0600u);
    EXPECT_EQ(static_cast<unsigned>(mode_of(dir / "secrets") & 0077), 0u);
    const std::string private_key = test::read_file(dir / "secrets/ed25519.key");
    EXPECT_TRUE(private_key.starts_with("-----BEGIN PRIVATE KEY-----\n"));
    const OpenSslSigner signer = OpenSslSigner::from_pem(private_key);
    EXPECT_EQ(signer.public_key_pem(), test::read_file(dir / "secrets/ed25519.pub"));

    const auto again = bot.run({"keygen"});
    EXPECT_EQ(again.code, 1);
    EXPECT_NE(again.err.find("never overwrites"), std::string::npos) << again.err;
    EXPECT_EQ(test::read_file(dir / "secrets/ed25519.key"), private_key);

    // An existing public key alone also stops it, and no private key is left behind.
    std::filesystem::remove(dir / "secrets/ed25519.key");
    EXPECT_EQ(bot.run({"keygen"}).code, 1);
    EXPECT_FALSE(std::filesystem::exists(dir / "secrets/ed25519.key"));
}

TEST(Validate, CatchesTamperingAndTheWrongKey) {
    TempDir dir;
    test::Bot bot(dir);
    ASSERT_EQ(bot.run({"refresh", "--live", "--provider", "storj"}).code, 0);
    ASSERT_EQ(bot.run({"publish", "--out", (dir / "out").string()}).code, 0);
    ASSERT_EQ(bot.run({"validate", (dir / "out/manifest.json").string()}).code, 0);

    // The wrong key.
    const host::KeyPairPem other = host::generate_key_pair();
    files::write_atomic(dir / "other.pub", other.public_key);
    const auto wrong = bot.run({"validate", (dir / "out").string(), "--public-key", (dir / "other.pub").string()});
    EXPECT_EQ(wrong.code, 1);
    EXPECT_NE(wrong.err.find("manifest.json: signature verification failed"), std::string::npos) << wrong.err;

    const auto profile = dir / "out/profiles/storj/global/standard.json";
    const std::string original = test::read_file(profile);
    std::string altered = original;
    altered.replace(altered.find("\"0.007\""), 7, "\"0.001\"");
    files::write_atomic(profile, altered);
    const auto tampered = bot.run({"validate", (dir / "out").string()});
    EXPECT_EQ(tampered.code, 1);
    EXPECT_NE(tampered.err.find("Profile hash mismatch for profiles/storj/global/standard.json"), std::string::npos)
        << tampered.err;

    files::write_atomic(profile, original);
    std::filesystem::remove(dir / "out/profiles/storj/global/standard.json.sig");
    const auto unsigned_profile = bot.run({"validate", (dir / "out").string()});
    EXPECT_EQ(unsigned_profile.code, 1);
    EXPECT_NE(unsigned_profile.err.find("standard.json.sig"), std::string::npos) << unsigned_profile.err;
}

TEST(Validate, RefusesAManifestWithTheReferencesUnreadParts) {
    // A manifest carrying full_catalog (the Python publisher's) is not this publisher's format.
    json::Value manifest = json::parse(test::read_golden("artifacts/manifest.json"));
    manifest["full_catalog"] = {{"href", "catalog/full.json.zst"}};
    EXPECT_THROW((void)manifest_from_json(manifest), ModelError);
}

}  // namespace
}  // namespace vh::pricebot
