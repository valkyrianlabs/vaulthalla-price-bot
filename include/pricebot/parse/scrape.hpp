// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/decimal.hpp"
#include "pricebot/parse/html.hpp"
#include "pricebot/parse/regex.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The reference's page-reading helpers (price_bot/scrape/parse.py) and the small helpers its providers share. Every
// failure throws ParseError with the type and message the reference raises at the same point.
namespace vh::pricebot::parse {

// Whether flat_text() treats the payload as HTML: b"<html" in payload[:4096].lower().
[[nodiscard]] bool looks_like_html(std::string_view payload);

// flat_text(payload): the page text with every whitespace run collapsed to one space. HTML (looks_like_html) is read
// through HtmlDocument::text(); anything else must be UTF-8 (UnicodeDecodeError otherwise, as payload.decode()).
[[nodiscard]] std::string flat_text(std::string_view payload);

// require_phrases(text, phrases): every phrase occurs in text, ignoring case; otherwise
// ValueError "Parser sentinel phrase(s) missing: a, b".
void require_phrases(std::string_view text, const std::vector<std::string_view>& phrases);

// Decimal(captured.replace(",", "")): InvalidOperation, as Python's, when the result is not a decimal number.
[[nodiscard]] Decimal decimal_from_capture(std::string_view captured);

// int(captured) for a run of ASCII digits. Python's int has no bound; a value beyond int64 fails here.
[[nodiscard]] std::int64_t integer_from_capture(std::string_view captured, std::string_view label);

// decimal_after(pattern, text, label=...): group 1 of the first match, searched with kPageFlags.
// ValueError "Could not parse decimal for <label>" when it does not match.
[[nodiscard]] Decimal decimal_after(std::string_view pattern, std::string_view text, std::string_view label);

// first_decimal(patterns, text, label=...): the decimal of the first pattern that matches, tried in order.
[[nodiscard]] Decimal first_decimal(const std::vector<std::string_view>& patterns, std::string_view text, std::string_view label);

// agreeing_decimal(patterns, text, label=...): the decimal every matching pattern agrees on (numerically); the first
// pattern's spelling of it is returned. ValueError "<label>: the page states different figures ['a', 'b']" otherwise.
[[nodiscard]] Decimal agreeing_decimal(const std::vector<std::string_view>& patterns, std::string_view text,
                                       std::string_view label);

// price_in(cell, label=...): the first dollar figure in a table cell (trailing dots dropped).
[[nodiscard]] Decimal price_in(std::string_view cell, std::string_view label);

// find_table(payload, headers, label=...): the first table whose header row names every one of headers (ignoring
// case). ValueError "<label>: no pricing table with columns ['a', 'b']" otherwise.
[[nodiscard]] HtmlTable find_table(const std::vector<HtmlTable>& tables, const std::vector<std::string_view>& headers,
                                   std::string_view label);

// A Markdown table row split into stripped cells as the reference splits one:
// [cell.strip() for cell in line.strip().strip("|").split("|")].
[[nodiscard]] std::vector<std::string> markdown_cells(std::string_view line);

// Group 1 of `regex` in `subject` as a decimal, or ValueError `message` when it does not match.
[[nodiscard]] Decimal captured_decimal(const Regex& regex, std::string_view subject, const std::string& message);

}  // namespace vh::pricebot::parse
