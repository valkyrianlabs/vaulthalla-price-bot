// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/files.hpp"

#include <cerrno>
#include <fcntl.h>
#include <random>
#include <system_error>
#include <unistd.h>

namespace vh::pricebot::files {

namespace {

[[noreturn]] void fail(const std::string& what, const std::filesystem::path& path, int error = errno) {
    throw std::system_error(error, std::generic_category(), what + " " + path.string());
}

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() {
        if (fd_ >= 0) ::close(fd_);
    }
    [[nodiscard]] int get() const { return fd_; }
    // close(2) can report a deferred write error, so the result is checked where it matters.
    int release_and_close() {
        const int result = ::close(fd_);
        fd_ = -1;
        return result;
    }

private:
    int fd_;
};

std::filesystem::path parent_of(const std::filesystem::path& path) {
    const auto parent = path.parent_path();
    return parent.empty() ? std::filesystem::path(".") : parent;
}

// Writes `bytes` to a new temporary file beside `path`, fsynced and closed. Returns its path.
std::filesystem::path write_temporary(const std::filesystem::path& path, std::string_view bytes, mode_t mode) {
    static thread_local std::mt19937_64 random{std::random_device{}()};
    const auto directory = parent_of(path);
    for (int attempt = 0; attempt < 16; ++attempt) {
        char suffix[17];
        static constexpr char kHex[] = "0123456789abcdef";
        std::uint64_t value = random();
        for (char& c : suffix) {
            c = kHex[value & 0xf];
            value >>= 4;
        }
        suffix[16] = '\0';
        const auto temporary = directory / ("." + path.filename().string() + ".tmp-" + suffix);
        Fd fd(::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode));
        if (fd.get() < 0) {
            if (errno == EEXIST) continue;
            fail("cannot create", temporary);
        }
        try {
            std::size_t written = 0;
            while (written < bytes.size()) {
                const ssize_t n = ::write(fd.get(), bytes.data() + written, bytes.size() - written);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    fail("cannot write", temporary);
                }
                written += static_cast<std::size_t>(n);
            }
            if (::fsync(fd.get()) != 0) fail("cannot fsync", temporary);
            if (fd.release_and_close() != 0) fail("cannot close", temporary);
        } catch (...) {
            ::unlink(temporary.c_str());
            throw;
        }
        return temporary;
    }
    fail("cannot pick a temporary name beside", path, EEXIST);
}

}  // namespace

void fsync_directory(const std::filesystem::path& directory) {
    Fd fd(::open(directory.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY));
    if (fd.get() < 0) fail("cannot open directory", directory);
    if (::fsync(fd.get()) != 0) fail("cannot fsync directory", directory);
}

void write_atomic(const std::filesystem::path& path, std::string_view bytes, mode_t mode) {
    const auto temporary = write_temporary(path, bytes, mode);
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        const int error = errno;
        ::unlink(temporary.c_str());
        fail("cannot replace", path, error);
    }
    fsync_directory(parent_of(path));
}

void create_exclusive(const std::filesystem::path& path, std::string_view bytes, mode_t mode) {
    const auto temporary = write_temporary(path, bytes, mode);
    const int linked = ::link(temporary.c_str(), path.c_str());
    const int error = errno;
    ::unlink(temporary.c_str());
    if (linked != 0) fail("cannot create", path, error);
    fsync_directory(parent_of(path));
}

std::string read(const std::filesystem::path& path, std::size_t max_bytes) {
    Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd.get() < 0) fail("cannot open", path);
    std::string out;
    char buffer[65536];
    for (;;) {
        const ssize_t n = ::read(fd.get(), buffer, sizeof buffer);
        if (n < 0) {
            if (errno == EINTR) continue;
            fail("cannot read", path);
        }
        if (n == 0) break;
        if (static_cast<std::size_t>(n) > max_bytes - out.size())
            fail("more than " + std::to_string(max_bytes) + " bytes in", path, EFBIG);
        out.append(buffer, static_cast<std::size_t>(n));
    }
    return out;
}

}  // namespace vh::pricebot::files
