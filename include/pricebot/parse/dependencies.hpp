// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

// The parsers' third-party libraries as this build linked them (THIRD_PARTY.md). The parsers themselves arrive in P1.
namespace vh::pricebot::parse {

struct RegexEngine {
    std::string version;  // PCRE2's own version string, e.g. "10.49 2026-09-28"
    bool jit{false};      // whether PCRE2 was built with JIT support (it must not be: no executable memory)
    bool unicode{false};  // whether PCRE2 was built with Unicode support (UTF-8 pages)
};

[[nodiscard]] RegexEngine regex_engine();

// The number of element nodes Gumbo builds for an HTML document (html, head and body included).
[[nodiscard]] std::size_t html_element_count(std::string_view html);

}  // namespace vh::pricebot::parse
