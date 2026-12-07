// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace vh::pricebot::test {

inline std::filesystem::path goldens_dir() { return PRICEBOT_GOLDENS_DIR; }

inline std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

inline std::string read_golden(const std::string& relative) { return read_file(goldens_dir() / relative); }

}  // namespace vh::pricebot::test
