// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/parse/regex.hpp"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <array>
#include <cstdint>

namespace vh::pricebot::parse {

namespace {

// Matching limits. The reference's patterns are bounded ({0,400}? and the like) and need a few thousand steps on a
// real page; these only stop a pathological page from taking unbounded time or memory.
constexpr std::uint32_t kMatchLimit = 10'000'000;
constexpr std::uint32_t kDepthLimit = 10'000'000;
constexpr std::uint32_t kHeapLimitKiB = 64 * 1024;

// What PCRE2's \s (Unicode Z, \t \n \v \f \r) lacks of Python's: U+001C..U+001F and U+0085.
constexpr std::string_view kExtraSpace = "\\x{1c}-\\x{1f}\\x{85}";

std::string pcre2_message(int code) {
    std::array<PCRE2_UCHAR, 256> buffer{};
    if (pcre2_get_error_message(code, buffer.data(), buffer.size()) < 0) return "PCRE2 error " + std::to_string(code);
    return reinterpret_cast<const char*>(buffer.data());
}

struct CodeDeleter {
    void operator()(pcre2_code* code) const { pcre2_code_free(code); }
};
struct MatchDataDeleter {
    void operator()(pcre2_match_data* data) const { pcre2_match_data_free(data); }
};
struct CompileContextDeleter {
    void operator()(pcre2_compile_context* context) const { pcre2_compile_context_free(context); }
};
struct MatchContextDeleter {
    void operator()(pcre2_match_context* context) const { pcre2_match_context_free(context); }
};

}  // namespace

std::string python_pattern_to_pcre2(std::string_view pattern) {
    std::string out;
    out.reserve(pattern.size() + 32);
    bool in_class = false;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c == '\\') {
            if (i + 1 >= pattern.size()) throw RegexError("pattern ends with a backslash: " + std::string(pattern));
            const char next = pattern[++i];
            if (next == 's') {
                if (in_class) {
                    out += "\\s";
                    out += kExtraSpace;
                } else {
                    out += "[\\s";
                    out += kExtraSpace;
                    out += ']';
                }
            } else if (next == 'S') {
                if (in_class) throw RegexError("\\S inside a character class is not supported: " + std::string(pattern));
                out += "[^\\s";
                out += kExtraSpace;
                out += ']';
            } else if (next == 'Z') {
                out += "\\z";  // Python's \Z is the very end, PCRE2's \z
            } else if (next == 'u' || next == 'U') {
                // Python's \uXXXX and \UXXXXXXXX; PCRE2 spells them \x{...}.
                const std::size_t digits = next == 'u' ? 4 : 8;
                const std::string_view hex = pattern.substr(i + 1, digits);
                if (hex.size() != digits || hex.find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos)
                    throw RegexError(std::string("incomplete escape \\") + next + " in pattern: " + std::string(pattern));
                out += "\\x{";
                out += hex;
                out += '}';
                i += digits;
            } else if (next == 'Q' || next == 'E' || next == 'N' || next == 'C') {
                throw RegexError(std::string("unsupported escape \\") + next + " in pattern: " + std::string(pattern));
            } else {
                out += c;
                out += next;
            }
            continue;
        }
        if (!in_class && c == '[') {
            in_class = true;
            out += c;
            // A ']' first in the set (after an optional '^') is a literal, in Python as in PCRE2.
            if (i + 1 < pattern.size() && pattern[i + 1] == '^') out += pattern[++i];
            if (i + 1 < pattern.size() && pattern[i + 1] == ']') out += pattern[++i];
            continue;
        }
        if (in_class && c == ']') in_class = false;
        out += c;
    }
    return out;
}

struct Regex::Impl {
    std::unique_ptr<pcre2_code, CodeDeleter> code;
    std::unique_ptr<pcre2_match_context, MatchContextDeleter> match_context;
    std::uint32_t capture_count{0};
};

Regex::Regex(std::string_view pattern, RegexFlags flags) : pattern_(pattern), impl_(std::make_unique<Impl>()) {
    const std::string translated = python_pattern_to_pcre2(pattern);
    std::uint32_t options = PCRE2_UTF | PCRE2_UCP | PCRE2_NEVER_BACKSLASH_C;
    if (flags.ignore_case) options |= PCRE2_CASELESS;
    if (flags.dot_all) options |= PCRE2_DOTALL;
    if (flags.multiline) options |= PCRE2_MULTILINE;

    std::unique_ptr<pcre2_compile_context, CompileContextDeleter> compile_context(pcre2_compile_context_create(nullptr));
    if (!compile_context) throw RegexError("out of memory");
    pcre2_set_newline(compile_context.get(), PCRE2_NEWLINE_LF);
    pcre2_set_bsr(compile_context.get(), PCRE2_BSR_UNICODE);

    int error = 0;
    PCRE2_SIZE offset = 0;
    impl_->code.reset(pcre2_compile(reinterpret_cast<PCRE2_SPTR>(translated.data()), translated.size(), options, &error,
                                    &offset, compile_context.get()));
    if (!impl_->code) {
        throw RegexError("invalid pattern " + std::string(pattern) + ": " + pcre2_message(error) + " at offset " +
                         std::to_string(offset) + " of " + translated);
    }
    if (pcre2_pattern_info(impl_->code.get(), PCRE2_INFO_CAPTURECOUNT, &impl_->capture_count) != 0)
        throw RegexError("pcre2_pattern_info failed");

    impl_->match_context.reset(pcre2_match_context_create(nullptr));
    if (!impl_->match_context) throw RegexError("out of memory");
    pcre2_set_match_limit(impl_->match_context.get(), kMatchLimit);
    pcre2_set_depth_limit(impl_->match_context.get(), kDepthLimit);
    pcre2_set_heap_limit(impl_->match_context.get(), kHeapLimitKiB);
}

Regex::~Regex() = default;
Regex::Regex(Regex&&) noexcept = default;
Regex& Regex::operator=(Regex&&) noexcept = default;

std::size_t Regex::group_count() const { return impl_->capture_count; }

std::optional<std::string_view> Match::group(std::size_t index) const {
    const auto& [first, last] = spans_.at(index);
    if (first == std::string_view::npos) return std::nullopt;
    return subject_.substr(first, last - first);
}

namespace {

// One pcre2_match from `start`. Returns false on no match; throws on any engine error (bad UTF-8, limits).
bool match_once(pcre2_code* code, pcre2_match_context* context, pcre2_match_data* data, std::string_view subject,
                std::size_t start, std::uint32_t options, const std::string& pattern) {
    const int rc = pcre2_match(code, reinterpret_cast<PCRE2_SPTR>(subject.data()), subject.size(), start, options, data, context);
    if (rc == PCRE2_ERROR_NOMATCH) return false;
    if (rc < 0) throw RegexError("matching " + pattern + ": " + pcre2_message(rc));
    return true;
}

}  // namespace

std::optional<Match> Regex::search(std::string_view subject) const {
    std::unique_ptr<pcre2_match_data, MatchDataDeleter> data(pcre2_match_data_create_from_pattern(impl_->code.get(), nullptr));
    if (!data) throw RegexError("out of memory");
    if (!match_once(impl_->code.get(), impl_->match_context.get(), data.get(), subject, 0, 0, pattern_)) return std::nullopt;
    const PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(data.get());
    const std::uint32_t pairs = pcre2_get_ovector_count(data.get());
    Match match;
    match.subject_ = subject;
    for (std::uint32_t i = 0; i <= impl_->capture_count; ++i) {
        if (i >= pairs || ovector[2 * i] == PCRE2_UNSET || ovector[2 * i] > ovector[2 * i + 1] || ovector[2 * i + 1] > subject.size())
            match.spans_.emplace_back(std::string_view::npos, std::string_view::npos);
        else
            match.spans_.emplace_back(ovector[2 * i], ovector[2 * i + 1]);
    }
    if (match.spans_.front().first == std::string_view::npos) throw RegexError("matching " + pattern_ + ": no match span");
    return match;
}

std::string Regex::replace_all(std::string_view subject, std::string_view replacement) const {
    std::unique_ptr<pcre2_match_data, MatchDataDeleter> data(pcre2_match_data_create_from_pattern(impl_->code.get(), nullptr));
    if (!data) throw RegexError("out of memory");
    std::string out;
    std::size_t copied = 0;
    std::size_t start = 0;
    std::uint32_t options = 0;  // the first call checks the subject's UTF-8; later calls need not
    while (start <= subject.size() &&
           match_once(impl_->code.get(), impl_->match_context.get(), data.get(), subject, start, options, pattern_)) {
        options = PCRE2_NO_UTF_CHECK;
        const PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(data.get());
        const std::size_t first = ovector[0];
        const std::size_t last = ovector[1];
        if (first >= last || last > subject.size()) throw RegexError("replace_all: " + pattern_ + " matched empty text");
        out.append(subject.substr(copied, first - copied));
        out.append(replacement);
        copied = last;
        start = last;
    }
    out.append(subject.substr(copied));
    return out;
}

}  // namespace vh::pricebot::parse
