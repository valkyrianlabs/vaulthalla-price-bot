// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/host/openssl_signing.hpp"

#include "pricebot/files.hpp"

#include <cerrno>
#include <fcntl.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <system_error>
#include <unistd.h>

namespace vh::pricebot::host {

namespace {

struct PkeyFree {
    void operator()(EVP_PKEY* key) const { EVP_PKEY_free(key); }
};
struct BioFree {
    void operator()(BIO* bio) const { BIO_free(bio); }
};
struct MdCtxFree {
    void operator()(EVP_MD_CTX* ctx) const { EVP_MD_CTX_free(ctx); }
};
struct PkeyCtxFree {
    void operator()(EVP_PKEY_CTX* ctx) const { EVP_PKEY_CTX_free(ctx); }
};
using Pkey = std::unique_ptr<EVP_PKEY, PkeyFree>;
using Bio = std::unique_ptr<BIO, BioFree>;

std::string openssl_error(const std::string& what) {
    std::string out = what;
    unsigned long code = 0;
    while ((code = ERR_get_error()) != 0) {
        char buffer[256];
        ERR_error_string_n(code, buffer, sizeof buffer);
        out += std::string(out == what ? ": " : "; ") + buffer;
    }
    return out;
}

Bio memory_bio(std::string_view data) {
    Bio bio(BIO_new_mem_buf(data.data(), static_cast<int>(data.size())));
    if (!bio) throw KeyError(openssl_error("cannot allocate a memory BIO"));
    return bio;
}

std::string bio_contents(BIO* bio) {
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio, &data);
    return size > 0 ? std::string(data, static_cast<std::size_t>(size)) : std::string();
}

// Refuses an encrypted private key instead of prompting for a pass phrase.
int no_passphrase(char* /*buffer*/, int /*size*/, int /*rwflag*/, void* /*userdata*/) { return -1; }

void require_ed25519(EVP_PKEY* key, const char* what) {
    if (EVP_PKEY_is_a(key, "ED25519") != 1) throw KeyError(std::string(what) + " is not an Ed25519 key");
}

std::string public_pem(EVP_PKEY* key) {
    Bio bio(BIO_new(BIO_s_mem()));
    if (!bio || PEM_write_bio_PUBKEY(bio.get(), key) != 1) throw KeyError(openssl_error("cannot write the public key"));
    return bio_contents(bio.get());
}

std::string read_key_file(const std::filesystem::path& path) {
    try {
        return files::read(path);
    } catch (const std::system_error& error) {
        throw KeyError(error.what());
    }
}

}  // namespace

struct OpenSslSigner::Key {
    Pkey key;
};
struct OpenSslVerifier::Key {
    Pkey key;
};

OpenSslSigner::OpenSslSigner(std::unique_ptr<Key> key) : key_(std::move(key)) {}
OpenSslSigner::OpenSslSigner(OpenSslSigner&&) noexcept = default;
OpenSslSigner& OpenSslSigner::operator=(OpenSslSigner&&) noexcept = default;
OpenSslSigner::~OpenSslSigner() = default;

OpenSslSigner OpenSslSigner::from_pem(std::string_view private_key_pem) {
    Bio bio = memory_bio(private_key_pem);
    Pkey key(PEM_read_bio_PrivateKey(bio.get(), nullptr, &no_passphrase, nullptr));
    if (!key) throw KeyError(openssl_error("cannot read the private key (unencrypted PKCS#8 PEM expected)"));
    require_ed25519(key.get(), "the private key");
    return OpenSslSigner(std::make_unique<Key>(Key{std::move(key)}));
}

OpenSslSigner OpenSslSigner::from_fd(int fd) {
    const std::string where = "file descriptor " + std::to_string(fd);
    if (fd < 0) throw KeyError(where + ": not a file descriptor");
    std::string pem;
    pem.reserve(kMaxKeyBytes);  // no reallocation, so no copy of the key is left behind unwiped
    int error = 0;
    char buffer[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n < 0) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        if (n == 0) break;
        if (pem.size() + static_cast<std::size_t>(n) > kMaxKeyBytes) {
            error = EFBIG;
            break;
        }
        pem.append(buffer, static_cast<std::size_t>(n));
    }
    OPENSSL_cleanse(buffer, sizeof buffer);
    ::close(fd);
    const auto wipe = [&pem] {
        if (!pem.empty()) OPENSSL_cleanse(pem.data(), pem.size());
    };
    if (error != 0) {
        wipe();
        throw KeyError(where + ": " + std::generic_category().message(error));
    }
    try {
        OpenSslSigner signer = from_pem(pem);
        wipe();
        return signer;
    } catch (const KeyError& e) {
        wipe();
        throw KeyError(where + ": " + e.what());
    }
}

OpenSslSigner OpenSslSigner::from_file(const std::filesystem::path& path) {
    try {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) throw KeyError(std::generic_category().message(errno));
        return from_fd(fd);
    } catch (const KeyError& error) {
        throw KeyError(path.string() + ": " + error.what());
    }
}

std::string OpenSslSigner::sign(std::string_view message) const {
    std::unique_ptr<EVP_MD_CTX, MdCtxFree> ctx(EVP_MD_CTX_new());
    if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key_->key.get()) != 1)
        throw KeyError(openssl_error("cannot start an Ed25519 signature"));
    std::string signature(64, '\0');
    std::size_t length = signature.size();
    if (EVP_DigestSign(ctx.get(), reinterpret_cast<unsigned char*>(signature.data()), &length,
                       reinterpret_cast<const unsigned char*>(message.data()), message.size()) != 1 ||
        length != 64)
        throw KeyError(openssl_error("Ed25519 signing failed"));
    return signature;
}

std::string OpenSslSigner::public_key_pem() const { return public_pem(key_->key.get()); }

OpenSslVerifier::OpenSslVerifier(std::unique_ptr<Key> key) : key_(std::move(key)) {}
OpenSslVerifier::OpenSslVerifier(OpenSslVerifier&&) noexcept = default;
OpenSslVerifier& OpenSslVerifier::operator=(OpenSslVerifier&&) noexcept = default;
OpenSslVerifier::~OpenSslVerifier() = default;

OpenSslVerifier OpenSslVerifier::from_pem(std::string_view public_key_pem) {
    Bio bio = memory_bio(public_key_pem);
    Pkey key(PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr));
    if (!key) throw KeyError(openssl_error("cannot read the public key (SubjectPublicKeyInfo PEM expected)"));
    require_ed25519(key.get(), "the public key");
    return OpenSslVerifier(std::make_unique<Key>(Key{std::move(key)}));
}

OpenSslVerifier OpenSslVerifier::from_file(const std::filesystem::path& path) {
    try {
        return from_pem(read_key_file(path));
    } catch (const KeyError& error) {
        throw KeyError(path.string() + ": " + error.what());
    }
}

bool OpenSslVerifier::verify(std::string_view message, std::string_view signature) const {
    if (signature.size() != 64) return false;
    std::unique_ptr<EVP_MD_CTX, MdCtxFree> ctx(EVP_MD_CTX_new());
    if (!ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key_->key.get()) != 1) {
        ERR_clear_error();
        return false;
    }
    const int ok = EVP_DigestVerify(ctx.get(), reinterpret_cast<const unsigned char*>(signature.data()), signature.size(),
                                    reinterpret_cast<const unsigned char*>(message.data()), message.size());
    ERR_clear_error();
    return ok == 1;
}

std::unique_ptr<Verifier> OpenSslVerifier::profile_verifier(std::string_view pem) const {
    try {
        auto verifier = from_pem(pem);
        if (public_pem(verifier.key_->key.get()) != pem) return {};
        return std::make_unique<OpenSslVerifier>(std::move(verifier));
    } catch (const KeyError&) {
        return {};
    }
}

namespace {
Pkey fresh_key() {
    std::unique_ptr<EVP_PKEY_CTX, PkeyCtxFree> ctx(EVP_PKEY_CTX_new_from_name(nullptr, "ED25519", nullptr));
    EVP_PKEY* raw = nullptr;
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) != 1 || EVP_PKEY_generate(ctx.get(), &raw) != 1)
        throw KeyError(openssl_error("cannot generate an Ed25519 key"));
    return Pkey(raw);
}
}  // namespace

OpenSslSigner OpenSslSigner::generate() {
    return OpenSslSigner(std::make_unique<Key>(Key{fresh_key()}));
}

KeyPairPem generate_key_pair() {
    Pkey key = fresh_key();
    Bio bio(BIO_new(BIO_s_mem()));
    if (!bio || PEM_write_bio_PrivateKey(bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1)
        throw KeyError(openssl_error("cannot write the private key"));
    return {bio_contents(bio.get()), public_pem(key.get())};
}

void write_new_key_pair(const std::filesystem::path& private_key_path, const std::filesystem::path& public_key_path) {
    for (const auto& path : {private_key_path, public_key_path}) {
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::symlink_status(path, ec)))
            throw KeyError(path.string() + " already exists; keygen never overwrites a key");
    }
    for (const auto& path : {private_key_path, public_key_path}) {
        const auto parent = path.parent_path();
        if (parent.empty() || std::filesystem::exists(parent)) continue;
        std::filesystem::create_directories(parent);
        std::filesystem::permissions(parent, std::filesystem::perms::owner_all);
    }
    const KeyPairPem pair = generate_key_pair();
    try {
        files::create_exclusive(private_key_path, pair.private_key, 0600);
    } catch (const std::system_error& error) {
        throw KeyError(error.code() == std::errc::file_exists
                           ? private_key_path.string() + " already exists; keygen never overwrites a key"
                           : std::string(error.what()));
    }
    try {
        files::create_exclusive(public_key_path, pair.public_key, 0644);
    } catch (const std::system_error& error) {
        // Without its public half the new private key is useless; take it back out so a retry starts clean.
        std::filesystem::remove(private_key_path);
        throw KeyError(error.code() == std::errc::file_exists
                           ? public_key_path.string() + " already exists; keygen never overwrites a key"
                           : std::string(error.what()));
    }
}

std::string openssl_sha256_hex(std::string_view data) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_Digest(data.data(), data.size(), digest, &length, EVP_sha256(), nullptr) != 1)
        throw KeyError(openssl_error("SHA-256 failed"));
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < length; ++i) {
        out += kHex[digest[i] >> 4];
        out += kHex[digest[i] & 0xf];
    }
    return out;
}

}  // namespace vh::pricebot::host
