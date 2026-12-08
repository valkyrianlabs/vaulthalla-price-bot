// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// Python str semantics over UTF-8, as far as the reference's parsers depend on them. Python works on code points;
// these functions take and return UTF-8 and give the same results, so a pattern or comparison that holds on the
// reference's text holds on ours.
//
// Every function except the decoders expects valid UTF-8 (what the decoders and the HTML extraction produce). On
// invalid input they never read out of bounds; an invalid byte counts as one code point.
namespace vh::pricebot::parse::text {

// bytes.decode("utf-8"): throws ParseError("UnicodeDecodeError", ...) with Python's message at the first invalid
// sequence. A byte order mark is kept, as Python keeps it.
[[nodiscard]] std::string decode_utf8_strict(std::string_view bytes);

// bytes.decode("utf-8", errors="replace"): each maximal invalid subsequence becomes one U+FFFD, as in Python.
[[nodiscard]] std::string decode_utf8_replace(std::string_view bytes);

// str.isspace(), which is also what `\s` matches in a Python str pattern: ASCII whitespace, U+001C..U+001F, U+0085,
// and the Unicode space separators, line and paragraph separators.
[[nodiscard]] bool is_space(char32_t code_point);

// str.strip(): Python whitespace removed from both ends.
[[nodiscard]] std::string_view strip(std::string_view text);

// str.strip(chars) for one ASCII character.
[[nodiscard]] std::string_view strip_char(std::string_view text, char c);

// re.sub(r"\s+", " ", text)
[[nodiscard]] std::string collapse_whitespace(std::string_view text);

// str.lower() as far as comparing with ASCII text goes: A-Z lowered, plus the two non-ASCII characters whose
// lowercase contains ASCII (U+0130 to "i" U+0307, U+212A KELVIN SIGN to "k"). Every other character is kept as it
// is, so finding or comparing an ASCII string in the result gives Python's answer, at Python's code point offsets.
[[nodiscard]] std::string lower(std::string_view text);

// str.splitlines(): splits on \n, \r, \r\n, \v, \f, U+001C..U+001E, U+0085, U+2028, U+2029; no trailing empty line.
[[nodiscard]] std::vector<std::string_view> split_lines(std::string_view text);

// str.split(sep) for one ASCII character (never drops empty fields).
[[nodiscard]] std::vector<std::string_view> split(std::string_view text, char separator);

// repr(str): quotes and escapes as Python does, for the error messages that quote page text. Non-printable code points
// are those of Unicode 15's Cc, Cf, Co, Cs, Zl, Zp and Zs (except space), and noncharacters; unassigned code points
// (which Python also escapes) are written as they are.
[[nodiscard]] std::string repr(std::string_view text);

// repr(list[str]): "['a', 'b']"
[[nodiscard]] std::string repr(const std::vector<std::string>& items);

// The number of code points in text, and the byte offset of code point `index` (text.size() past the end).
[[nodiscard]] std::size_t code_point_count(std::string_view text);
[[nodiscard]] std::size_t byte_offset(std::string_view text, std::size_t code_point_index);

}  // namespace vh::pricebot::parse::text
