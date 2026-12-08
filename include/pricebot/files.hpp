// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/types.h>

// File writes that never leave a half-written file behind: state files, published artifacts and keys.
namespace vh::pricebot::files {

// Replaces `path` with `bytes`: a temporary file in the same directory is written, fsynced and renamed over `path`,
// then the directory is fsynced, so a crash leaves either the old file or the new one. `mode` is the new file's
// permission bits (before the umask). Throws std::system_error; the temporary file is removed on failure.
void write_atomic(const std::filesystem::path& path, std::string_view bytes, mode_t mode = 0644);

// Like write_atomic, but refuses to replace an existing file: the temporary file is hard-linked to `path`, which
// fails if `path` exists. Throws std::system_error (EEXIST when the file exists).
void create_exclusive(const std::filesystem::path& path, std::string_view bytes, mode_t mode);

// fsync(2) on a directory, so entries created or renamed in it survive a crash. Throws std::system_error.
void fsync_directory(const std::filesystem::path& directory);

// The whole file. Throws std::system_error; EFBIG when it holds more than `max_bytes` (nothing past that is read).
[[nodiscard]] std::string read(const std::filesystem::path& path, std::size_t max_bytes = SIZE_MAX);

}  // namespace vh::pricebot::files
