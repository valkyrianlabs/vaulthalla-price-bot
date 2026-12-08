// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/parse/scrape.hpp"

#include "pricebot/parse/text.hpp"
#include "pricebot/parser.hpp"

#include <algorithm>
#include <limits>

namespace vh::pricebot::parse {

bool looks_like_html(std::string_view payload) {
    std::string head(payload.substr(0, 4096));
    for (char& c : head)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return head.find("<html") != std::string::npos;
}

std::string flat_text(std::string_view payload) {
    const std::string text = looks_like_html(payload) ? HtmlDocument::parse(payload).text() : text::decode_utf8_strict(payload);
    return text::collapse_whitespace(text);
}

void require_phrases(std::string_view text, const std::vector<std::string_view>& phrases) {
    const std::string lowered = text::lower(text);
    std::string missing;
    for (const std::string_view phrase : phrases) {
        if (lowered.find(text::lower(phrase)) != std::string::npos) continue;
        if (!missing.empty()) missing += ", ";
        missing += phrase;
    }
    if (!missing.empty()) throw ParseError::value_error("Parser sentinel phrase(s) missing: " + missing);
}

Decimal decimal_from_capture(std::string_view captured) {
    std::string digits;
    digits.reserve(captured.size());
    for (const char c : captured)
        if (c != ',') digits += c;
    try {
        return Decimal::parse(digits);
    } catch (const DecimalError&) {
        // What decimal.Decimal raises for text that is not a number.
        throw ParseError("InvalidOperation", "[<class 'decimal.ConversionSyntax'>]");
    }
}

std::int64_t integer_from_capture(std::string_view captured, std::string_view label) {
    if (captured.empty()) throw ParseError::value_error("invalid literal for int() with base 10: ''");
    std::int64_t value = 0;
    for (const char c : captured) {
        if (c < '0' || c > '9') throw ParseError::value_error("invalid literal for int() with base 10: " + text::repr(captured));
        const int digit = c - '0';
        if (value > (std::numeric_limits<std::int64_t>::max() - digit) / 10)
            throw ParseError::value_error(std::string(label) + ": " + std::string(captured) + " is too large");
        value = value * 10 + digit;
    }
    return value;
}

Decimal captured_decimal(const Regex& regex, std::string_view subject, const std::string& message) {
    const auto match = regex.search(subject);
    if (!match) throw ParseError::value_error(message);
    const auto group = match->group(1);
    if (!group) throw ParseError("AttributeError", "'NoneType' object has no attribute 'replace'");
    return decimal_from_capture(*group);
}

Decimal decimal_after(std::string_view pattern, std::string_view text, std::string_view label) {
    return captured_decimal(Regex(pattern, kPageFlags), text, "Could not parse decimal for " + std::string(label));
}

Decimal first_decimal(const std::vector<std::string_view>& patterns, std::string_view text, std::string_view label) {
    for (const std::string_view pattern : patterns) {
        const Regex regex(pattern, kPageFlags);
        if (regex.search(text)) return captured_decimal(regex, text, "");
    }
    throw ParseError::value_error("Could not parse decimal for " + std::string(label));
}

Decimal agreeing_decimal(const std::vector<std::string_view>& patterns, std::string_view text, std::string_view label) {
    // set(found.values()): numerically equal figures collapse to the first one found.
    std::vector<Decimal> values;
    for (const std::string_view pattern : patterns) {
        const Regex regex(pattern, kPageFlags);
        if (!regex.search(text)) continue;
        const Decimal value = captured_decimal(regex, text, "");
        if (std::none_of(values.begin(), values.end(), [&](const Decimal& seen) { return seen == value; }))
            values.push_back(value);
    }
    if (values.empty()) throw ParseError::value_error("Could not parse decimal for " + std::string(label));
    if (values.size() > 1) {
        std::vector<std::string> figures;
        for (const Decimal& value : values) figures.push_back(value.to_string());
        std::sort(figures.begin(), figures.end());
        throw ParseError::value_error(std::string(label) + ": the page states different figures " + text::repr(figures));
    }
    return values.front();
}

Decimal price_in(std::string_view cell, std::string_view label) {
    static const Regex dollar(R"(\$\s*([0-9][0-9.,]*))");
    const auto match = dollar.search(cell);
    if (!match) throw ParseError::value_error("Could not parse decimal for " + std::string(label) + " from " + text::repr(cell));
    std::string figure;
    const std::string_view digits = match->group(1).value_or("");
    for (const char c : digits)
        if (c != ',') figure += c;
    while (!figure.empty() && figure.back() == '.') figure.pop_back();  // .rstrip(".")
    return decimal_from_capture(figure);
}

HtmlTable find_table(const std::vector<HtmlTable>& tables, const std::vector<std::string_view>& headers, std::string_view label) {
    for (const HtmlTable& table : tables) {
        std::vector<std::string> names;
        for (const std::string& name : table.headers) names.push_back(text::lower(name));
        const bool all = std::all_of(headers.begin(), headers.end(), [&](std::string_view header) {
            return std::find(names.begin(), names.end(), text::lower(header)) != names.end();
        });
        if (all) return table;
    }
    std::vector<std::string> wanted(headers.begin(), headers.end());
    throw ParseError::value_error(std::string(label) + ": no pricing table with columns " + text::repr(wanted));
}

std::vector<std::string> markdown_cells(std::string_view line) {
    std::vector<std::string> cells;
    for (const std::string_view cell : text::split(text::strip_char(text::strip(line), '|'), '|'))
        cells.emplace_back(text::strip(cell));
    return cells;
}

}  // namespace vh::pricebot::parse
