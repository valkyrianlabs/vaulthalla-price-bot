// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

// HTML pages as the reference reads them with BeautifulSoup over lxml (price_bot/scrape/parse.py), built on Gumbo's
// HTML5 tree.
//
// Text: the strings BeautifulSoup's get_text() yields, in document order: text between element boundaries, but not
// comments, CDATA, or anything inside <script>, <style>, <template>, <rt> or <rp> (BeautifulSoup gives those their own
// string classes, which get_text() skips). Where the HTML5 tree builder and lxml disagree about a boundary, lxml's
// wins: a start tag HTML5 ignores inside text (a stray <td>, a nested <form>; not <html>, <body>, <head>) and the end
// tags </body> and </html> still end a string, and the empty <p> and <br> HTML5 makes of a stray </p> or </br> do not.
// Before parsing, a leading UTF-8 byte order mark is dropped and NUL bytes become U+FFFD, as lxml does. Pages are read as UTF-8 and invalid sequences become U+FFFD; BeautifulSoup would instead re-decode such a
// page as windows-1252, which changes only non-ASCII text.
//
// Limits: the payload is refused above kMaxHtmlBytes, Gumbo's memory is capped (kMaxParserMemory) and freed without
// recursion, and reading tables is bounded in work and output, so a hostile page can neither exhaust memory nor
// overflow the stack through deep nesting. (Gumbo's tree construction is superlinear on some pathological inputs; the
// size cap bounds that, and the sandboxed helper's CPU limit is the backstop.)
namespace vh::pricebot::parse {

inline constexpr std::size_t kMaxHtmlBytes = 16u * 1024 * 1024;
inline constexpr std::size_t kMaxParserMemory = 512u * 1024 * 1024;

// An HTML table keyed by column header and row label, whitespace collapsed (the reference's HtmlTable). Rows with a
// single cell (captions spanning the table) are skipped; of two rows with the same label the first is kept.
struct HtmlTable {
    std::vector<std::string> headers;
    std::map<std::string, std::vector<std::string>> rows;  // key: the row label, lowercased

    // The index of the column whose header equals `header` ignoring case. Throws ParseError (ValueError) naming the
    // columns, with the reference's message.
    [[nodiscard]] std::size_t column(std::string_view header) const;

    // The cell in row `row_label` (ignoring case) under `header`. Throws ParseError (ValueError) as the reference.
    [[nodiscard]] const std::string& cell(std::string_view row_label, std::string_view header) const;
};

class HtmlDocument {
public:
    // Throws ParseError (ValueError) for a payload above kMaxHtmlBytes or a page whose tree needs more than
    // memory_limit bytes (kMaxParserMemory; lower only in tests).
    static HtmlDocument parse(std::string_view payload, std::size_t memory_limit = kMaxParserMemory);

    // soup.get_text("\n", strip=True): every string stripped of Python whitespace, empty ones dropped, joined by "\n".
    [[nodiscard]] std::string text() const;

    // Every <table> in document order (nested tables too), read as the reference's html_tables() reads them.
    [[nodiscard]] std::vector<HtmlTable> tables() const;

private:
    enum class Kind : std::uint8_t { element, text };
    enum class Tag : std::uint8_t { other, table, tr, td, th };
    struct Node {
        Kind kind{Kind::element};
        Tag tag{Tag::other};
        std::size_t subtree_end{0};  // preorder index one past the node's last descendant
        std::size_t table{0};        // preorder index of the nearest <table> ancestor, or npos
        std::string text;            // text nodes BeautifulSoup's get_text() yields
    };

    // The text of the subtree at `index`, as tag.get_text(separator, strip=True).
    [[nodiscard]] std::string subtree_text(std::size_t index, std::string_view separator) const;
    // _cell_text(): get_text(" ", strip=True), whitespace collapsed, stripped.
    [[nodiscard]] std::string cell_text(std::size_t index) const;

    std::vector<Node> nodes_;  // preorder: the document's element and text nodes
};

}  // namespace vh::pricebot::parse
