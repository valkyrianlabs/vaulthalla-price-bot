// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Compiled PCRE2 patterns (8-bit, no JIT) with Python `re` semantics on str: UTF-8 subjects matched by code point,
// Unicode-aware \b, \w, \d and case-insensitive matching, `\s` exactly Python's whitespace set (PCRE2's lacks
// U+001C..U+001F and U+0085, so the pattern is rewritten to add them), and `.` excluding only "\n" unless dot-all.
// Lazy quantifiers and lookarounds behave as in Python: both engines are backtracking, leftmost-first.
namespace vh::pricebot::parse {

// A pattern that does not compile (the message gives PCRE2's reason and the offset), or a match that exceeded the
// engine's limits (which no reference pattern comes near on a real page).
class RegexError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct RegexFlags {
    bool ignore_case{false};  // re.IGNORECASE
    bool dot_all{false};      // re.DOTALL
    bool multiline{false};    // re.MULTILINE
};

// re.IGNORECASE | re.MULTILINE | re.DOTALL: what the reference's decimal helpers search with.
inline constexpr RegexFlags kPageFlags{true, true, true};

class Match {
public:
    // The text of group `index` (0: the whole match), or nullopt if that group did not take part. Throws
    // std::out_of_range for a group the pattern does not have.
    [[nodiscard]] std::optional<std::string_view> group(std::size_t index) const;
    [[nodiscard]] std::size_t start() const { return spans_.front().first; }
    [[nodiscard]] std::size_t end() const { return spans_.front().second; }

private:
    friend class Regex;
    std::string_view subject_;
    std::vector<std::pair<std::size_t, std::size_t>> spans_;  // byte offsets; npos for an unset group
};

class Regex {
public:
    // Throws RegexError for a pattern PCRE2 rejects, for `\S` inside a character class (not expressible after the
    // `\s` rewrite), and for the escapes PCRE2 reads differently from Python (\Q, \E, \N, \C). No reference pattern
    // uses any of them. Python's \uXXXX, \UXXXXXXXX and \Z are translated.
    Regex(std::string_view pattern, RegexFlags flags = {});
    ~Regex();
    Regex(Regex&&) noexcept;
    Regex& operator=(Regex&&) noexcept;
    Regex(const Regex&) = delete;
    Regex& operator=(const Regex&) = delete;

    // re.search: the leftmost match in subject (valid UTF-8), or nullopt. The match refers into subject.
    [[nodiscard]] std::optional<Match> search(std::string_view subject) const;

    // re.sub(pattern, replacement, subject) with a literal replacement, for patterns that cannot match empty text.
    [[nodiscard]] std::string replace_all(std::string_view subject, std::string_view replacement) const;

    [[nodiscard]] const std::string& pattern() const { return pattern_; }
    [[nodiscard]] std::size_t group_count() const;

private:
    struct Impl;
    std::string pattern_;
    std::unique_ptr<Impl> impl_;
};

// The pattern PCRE2 compiles for a Python pattern: `\s` widened to Python's whitespace (exposed for tests).
[[nodiscard]] std::string python_pattern_to_pcre2(std::string_view pattern);

}  // namespace vh::pricebot::parse
