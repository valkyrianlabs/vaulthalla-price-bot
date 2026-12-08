// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/parse/text.hpp"

#include "pricebot/parser.hpp"

#include <array>
#include <cstdint>
#include <utility>

namespace vh::pricebot::parse::text {

namespace {

struct Decoded {
    char32_t code_point;
    std::size_t length;  // bytes consumed; 0 only at the end of the input
};

// One step of a UTF-8 decoder that follows Python's (and Unicode's "maximal subpart") error rules.
struct Utf8Step {
    bool valid;
    char32_t code_point;  // valid only
    std::size_t length;   // valid: the sequence; invalid: the maximal invalid subpart (at least 1)
    const char* reason;   // invalid only: Python's reason text
};

Utf8Step utf8_step(std::string_view bytes, std::size_t pos) {
    const auto at = [&](std::size_t i) { return static_cast<unsigned char>(bytes[i]); };
    const unsigned char lead = at(pos);
    if (lead < 0x80) return {true, lead, 1, nullptr};
    std::size_t needed = 0;
    unsigned char low = 0x80;
    unsigned char high = 0xBF;
    char32_t value = 0;
    if (lead >= 0xC2 && lead <= 0xDF) {
        needed = 1;
        value = lead & 0x1F;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        needed = 2;
        value = lead & 0x0F;
        if (lead == 0xE0) low = 0xA0;
        if (lead == 0xED) high = 0x9F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        needed = 3;
        value = lead & 0x07;
        if (lead == 0xF0) low = 0x90;
        if (lead == 0xF4) high = 0x8F;
    } else {
        return {false, 0, 1, "invalid start byte"};
    }
    for (std::size_t k = 1; k <= needed; ++k) {
        if (pos + k >= bytes.size()) return {false, 0, k, "unexpected end of data"};
        const unsigned char c = at(pos + k);
        const unsigned char lo = k == 1 ? low : 0x80;
        const unsigned char hi = k == 1 ? high : 0xBF;
        if (c < lo || c > hi) return {false, 0, k, "invalid continuation byte"};
        value = (value << 6) | (c & 0x3F);
    }
    return {true, value, needed + 1, nullptr};
}

// Decoding of text already known to be UTF-8 (an invalid byte reads as U+FFFD, one byte long).
Decoded decode_at(std::string_view text, std::size_t pos) {
    if (pos >= text.size()) return {0, 0};
    const Utf8Step step = utf8_step(text, pos);
    if (!step.valid) return {0xFFFD, 1};
    return {step.code_point, step.length};
}

// The code point that ends at `end` (exclusive), for stripping from the right.
Decoded decode_before(std::string_view text, std::size_t end) {
    std::size_t start = end;
    for (int k = 0; k < 4 && start > 0; ++k) {
        --start;
        if ((static_cast<unsigned char>(text[start]) & 0xC0) != 0x80) break;
    }
    const Decoded d = decode_at(text, start);
    if (start + d.length != end) return {0xFFFD, 1};  // not a whole sequence: treat the last byte alone
    return d;
}

void append_utf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

bool is_line_break(char32_t cp) {
    switch (cp) {
        case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x1C: case 0x1D: case 0x1E: case 0x85: case 0x2028: case 0x2029:
            return true;
        default:
            return false;
    }
}

// Non-printable assigned code points (str.isprintable() is false), Unicode 15.0, as inclusive ranges.
constexpr std::array<std::pair<char32_t, char32_t>, 28> kNonPrintable{{
    {0x0, 0x1f},         {0x7f, 0xa0},         {0xad, 0xad},       {0x600, 0x605},     {0x61c, 0x61c},
    {0x6dd, 0x6dd},      {0x70f, 0x70f},       {0x890, 0x891},     {0x8e2, 0x8e2},     {0x1680, 0x1680},
    {0x180e, 0x180e},    {0x2000, 0x200f},     {0x2028, 0x202f},   {0x205f, 0x2064},   {0x2066, 0x206f},
    {0x3000, 0x3000},    {0xd800, 0xf8ff},     {0xfeff, 0xfeff},   {0xfff9, 0xfffb},   {0x110bd, 0x110bd},
    {0x110cd, 0x110cd},  {0x13430, 0x1343f},   {0x1bca0, 0x1bca3}, {0x1d173, 0x1d17a}, {0xe0001, 0xe0001},
    {0xe0020, 0xe007f},  {0xf0000, 0xffffd},   {0x100000, 0x10fffd},
}};

bool is_printable(char32_t cp) {
    if (cp >= 0xFDD0 && cp <= 0xFDEF) return false;  // noncharacters (unassigned, so Python escapes them)
    if ((cp & 0xFFFE) == 0xFFFE) return false;
    for (const auto& [first, last] : kNonPrintable)
        if (cp >= first && cp <= last) return false;
    return true;
}

void append_hex(std::string& out, char32_t value, int digits) {
    constexpr std::string_view hex = "0123456789abcdef";
    for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4) out += hex[(value >> shift) & 0xF];
}

}  // namespace

std::string decode_utf8_strict(std::string_view bytes) {
    std::size_t pos = 0;
    while (pos < bytes.size()) {
        const Utf8Step step = utf8_step(bytes, pos);
        if (!step.valid) {
            std::string message = "'utf-8' codec can't decode ";
            if (step.length == 1) {
                message += "byte 0x";
                append_hex(message, static_cast<unsigned char>(bytes[pos]), 2);
                message += " in position " + std::to_string(pos);
            } else {
                message += "bytes in position " + std::to_string(pos) + "-" + std::to_string(pos + step.length - 1);
            }
            throw ParseError("UnicodeDecodeError", message + ": " + step.reason);
        }
        pos += step.length;
    }
    return std::string(bytes);
}

std::string decode_utf8_replace(std::string_view bytes) {
    std::string out;
    out.reserve(bytes.size());
    std::size_t pos = 0;
    while (pos < bytes.size()) {
        const Utf8Step step = utf8_step(bytes, pos);
        if (step.valid)
            out.append(bytes.substr(pos, step.length));
        else
            out += "\xEF\xBF\xBD";
        pos += step.length;
    }
    return out;
}

bool is_space(char32_t cp) {
    switch (cp) {
        case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x1C: case 0x1D: case 0x1E: case 0x1F: case 0x20:
        case 0x85: case 0xA0: case 0x1680: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000:
            return true;
        default:
            return cp >= 0x2000 && cp <= 0x200A;
    }
}

std::string_view strip(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size()) {
        const Decoded d = decode_at(text, begin);
        if (!is_space(d.code_point)) break;
        begin += d.length;
    }
    std::size_t end = text.size();
    while (end > begin) {
        const Decoded d = decode_before(text, end);
        if (!is_space(d.code_point)) break;
        end -= d.length;
    }
    return text.substr(begin, end - begin);
}

std::string_view strip_char(std::string_view text, char c) {
    const auto begin = text.find_first_not_of(c);
    if (begin == std::string_view::npos) return text.substr(text.size());
    const auto end = text.find_last_not_of(c);
    return text.substr(begin, end - begin + 1);
}

std::string collapse_whitespace(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    bool in_space = false;
    while (pos < text.size()) {
        const Decoded d = decode_at(text, pos);
        if (is_space(d.code_point)) {
            if (!in_space) out += ' ';
            in_space = true;
        } else {
            out.append(text.substr(pos, d.length));
            in_space = false;
        }
        pos += d.length;
    }
    return out;
}

std::string lower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    while (pos < text.size()) {
        const Decoded d = decode_at(text, pos);
        if (d.code_point >= 'A' && d.code_point <= 'Z')
            out += static_cast<char>(d.code_point - 'A' + 'a');
        else if (d.code_point == 0x130)
            out += "i\xCC\x87";
        else if (d.code_point == 0x212A)
            out += 'k';
        else
            out.append(text.substr(pos, d.length));
        pos += d.length;
    }
    return out;
}

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const Decoded d = decode_at(text, pos);
        if (is_line_break(d.code_point)) {
            lines.push_back(text.substr(start, pos - start));
            pos += d.length;
            if (d.code_point == '\r' && pos < text.size() && text[pos] == '\n') ++pos;
            start = pos;
        } else {
            pos += d.length;
        }
    }
    if (start < text.size()) lines.push_back(text.substr(start));
    return lines;
}

std::vector<std::string_view> split(std::string_view text, char separator) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) {
        const auto at = text.find(separator, start);
        if (at == std::string_view::npos) break;
        out.push_back(text.substr(start, at - start));
        start = at + 1;
    }
    out.push_back(text.substr(start));
    return out;
}

std::string repr(std::string_view text) {
    const bool has_single = text.find('\'') != std::string_view::npos;
    const bool has_double = text.find('"') != std::string_view::npos;
    const char quote = has_single && !has_double ? '"' : '\'';
    std::string out(1, quote);
    std::size_t pos = 0;
    while (pos < text.size()) {
        const Decoded d = decode_at(text, pos);
        const char32_t cp = d.code_point;
        if (cp == static_cast<char32_t>(quote) || cp == '\\') {
            out += '\\';
            out += static_cast<char>(cp);
        } else if (cp == '\t') {
            out += "\\t";
        } else if (cp == '\n') {
            out += "\\n";
        } else if (cp == '\r') {
            out += "\\r";
        } else if (!is_printable(cp)) {
            if (cp < 0x100) {
                out += "\\x";
                append_hex(out, cp, 2);
            } else if (cp < 0x10000) {
                out += "\\u";
                append_hex(out, cp, 4);
            } else {
                out += "\\U";
                append_hex(out, cp, 8);
            }
        } else {
            append_utf8(out, cp);
        }
        pos += d.length;
    }
    out += quote;
    return out;
}

std::string repr(const std::vector<std::string>& items) {
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += ", ";
        out += repr(items[i]);
    }
    return out + "]";
}

std::size_t code_point_count(std::string_view text) {
    std::size_t count = 0;
    for (std::size_t pos = 0; pos < text.size(); pos += decode_at(text, pos).length) ++count;
    return count;
}

std::size_t byte_offset(std::string_view text, std::size_t code_point_index) {
    std::size_t pos = 0;
    for (std::size_t i = 0; i < code_point_index && pos < text.size(); ++i) pos += decode_at(text, pos).length;
    return pos;
}

}  // namespace vh::pricebot::parse::text
