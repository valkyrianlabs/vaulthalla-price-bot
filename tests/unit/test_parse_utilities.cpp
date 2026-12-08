// Copyright (c) 2026 Valkyrian Labs LLC
//
// The parse utilities against Python: utility-vectors.json records what the reference's text_from_html and
// html_tables, Python's str methods and its re module give for small edge cases (tests/goldens/regenerate.py).
#include "parse_support.hpp"
#include "pricebot/parse/html.hpp"
#include "pricebot/parse/regex.hpp"
#include "pricebot/parse/scrape.hpp"
#include "pricebot/parse/text.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <vector>

namespace vh::pricebot {
namespace {

namespace text = parse::text;

const json::Value& vectors() {
    static const json::Value value = test::read_parser_golden("utility-vectors.json");
    return value;
}

std::vector<std::string> strings(const std::vector<std::string_view>& views) { return {views.begin(), views.end()}; }

TEST(HtmlText, MatchesBeautifulSoupOverLxml) {
    for (const json::Value& v : vectors().at("html")) {
        const std::string html = v.at("html").get<std::string>();
        SCOPED_TRACE(html);
        const parse::HtmlDocument doc = parse::HtmlDocument::parse(html);
        EXPECT_EQ(doc.text(), v.at("text").get<std::string>());
        json::Value tables = json::Value::array();
        for (const parse::HtmlTable& table : doc.tables()) {
            json::Value rows = json::Value::object();
            for (const auto& [label, cells] : table.rows) rows[label] = cells;
            tables.push_back({{"headers", table.headers}, {"rows", rows}});
        }
        EXPECT_EQ(json::dump(tables), json::dump(v.at("tables")));
    }
}

TEST(PythonStr, StripCollapseSplitlinesReprAndLowerMatchPython) {
    for (const json::Value& v : vectors().at("strings")) {
        const std::string s = v.at("s").get<std::string>();
        SCOPED_TRACE(text::repr(s));
        EXPECT_EQ(text::repr(s), v.at("repr").get<std::string>());
        EXPECT_EQ(std::string(text::strip(s)), v.at("strip").get<std::string>());
        EXPECT_EQ(text::collapse_whitespace(s), v.at("collapse").get<std::string>());
        EXPECT_EQ(strings(text::split_lines(s)), v.at("splitlines").get<std::vector<std::string>>());
        EXPECT_EQ(parse::markdown_cells(s), v.at("markdown_cells").get<std::vector<std::string>>());
        // str.lower().find(ascii) at Python's code point offsets.
        const std::string lowered = text::lower(s);
        for (auto it = v.at("lower_finds").begin(); it != v.at("lower_finds").end(); ++it) {
            const auto at = lowered.find(text::lower(it.key()));
            const long expected = it.value().get<long>();
            if (expected < 0) {
                EXPECT_EQ(at, std::string::npos) << it.key();
            } else {
                ASSERT_NE(at, std::string::npos) << it.key();
                EXPECT_EQ(static_cast<long>(text::code_point_count(std::string_view(lowered).substr(0, at))), expected) << it.key();
            }
        }
    }
}

TEST(PythonRe, SearchMatchesPythonOnUnicodeSubjects) {
    for (const json::Value& v : vectors().at("regex")) {
        const std::string pattern = v.at("pattern").get<std::string>();
        SCOPED_TRACE(pattern + " on " + text::repr(v.at("subject").get<std::string>()));
        const parse::Regex regex(pattern, {v.at("ignore_case").get<bool>(), v.at("dot_all").get<bool>(), v.at("multiline").get<bool>()});
        const std::string subject = v.at("subject").get<std::string>();  // the match refers into it
        const auto match = regex.search(subject);
        if (v.at("match").is_null()) {
            EXPECT_FALSE(match.has_value());
        } else {
            ASSERT_TRUE(match.has_value());
            const auto group = match->group(regex.group_count() > 0 ? 1 : 0);
            ASSERT_TRUE(group.has_value());
            EXPECT_EQ(std::string(*group), v.at("match").get<std::string>());
        }
    }
}

TEST(PythonBytes, DecodeStrictAndReplaceMatchPython) {
    for (const json::Value& v : vectors().at("decode")) {
        const std::string bytes = test::from_hex(v.at("hex").get<std::string>());
        SCOPED_TRACE(v.at("hex").get<std::string>());
        EXPECT_EQ(text::decode_utf8_replace(bytes), v.at("replace").get<std::string>());
        const json::Value& strict = v.at("strict");
        if (strict.contains("text")) {
            EXPECT_EQ(text::decode_utf8_strict(bytes), strict.at("text").get<std::string>());
        } else {
            try {
                (void)text::decode_utf8_strict(bytes);
                ADD_FAILURE() << "decoded";
            } catch (const ParseError& error) {
                EXPECT_EQ(error.describe(), strict.at("error").get<std::string>());
            }
        }
    }
}

TEST(Regex, ReportsABadPatternClearly) {
    try {
        const parse::Regex regex("a(b");
        FAIL() << "compiled";
    } catch (const parse::RegexError& error) {
        const std::string message = error.what();
        EXPECT_NE(message.find("invalid pattern a(b"), std::string::npos) << message;
        EXPECT_NE(message.find("offset"), std::string::npos) << message;
    }
    EXPECT_THROW(parse::Regex(R"([\S])"), parse::RegexError);
    EXPECT_THROW(parse::Regex(R"(\Qx\E)"), parse::RegexError);
    EXPECT_THROW(parse::Regex(R"(\u12)"), parse::RegexError);
    EXPECT_THROW(parse::Regex("a\\"), parse::RegexError);
}

TEST(Regex, CapturesAndUnsetGroups) {
    const parse::Regex regex(R"((a)|(b))");
    const auto match = regex.search("xb");
    ASSERT_TRUE(match);
    EXPECT_EQ(match->start(), 1u);
    EXPECT_EQ(match->end(), 2u);
    EXPECT_FALSE(match->group(1).has_value());
    EXPECT_EQ(match->group(2).value(), "b");
    EXPECT_THROW((void)match->group(3), std::out_of_range);
    EXPECT_EQ(parse::Regex(R"(<sup>.*?</sup>)").replace_all("a<sup>1</sup>b<sup>2</sup>", ""), "ab");
}

TEST(Regex, RefusesInvalidUtf8Subjects) {
    EXPECT_THROW((void)parse::Regex("x").search("\xff"), parse::RegexError);
}

TEST(Scrape, HelpersFailWithTheReferenceMessages) {
    const auto describe = [](auto&& call) -> std::string {
        try {
            call();
        } catch (const ParseError& error) {
            return error.describe();
        }
        return "no error";
    };
    EXPECT_EQ(describe([] { parse::require_phrases("Backblaze b2 and CLASS d", {"backblaze B2", "Class D", "2,500", "x"}); }),
              "ValueError: Parser sentinel phrase(s) missing: 2,500, x");
    EXPECT_EQ(describe([] { (void)parse::decimal_after(R"(at \$([0-9.]+))", "at $", "B2 storage"); }),
              "ValueError: Could not parse decimal for B2 storage");
    EXPECT_EQ(describe([] { (void)parse::decimal_after(R"(at \$([0-9.]+))", "AT $1.2.3", "x"); }),
              "InvalidOperation: [<class 'decimal.ConversionSyntax'>]");
    EXPECT_EQ(describe([] { (void)parse::first_decimal({"nope", "nor"}, "text", "B2 Overdrive"); }),
              "ValueError: Could not parse decimal for B2 Overdrive");
    EXPECT_EQ(describe([] { (void)parse::agreeing_decimal({R"(a \$([0-9.]+))", R"(b \$([0-9.]+))", R"(c \$([0-9.]+))"},
                                                          "a $10 b $9.5 c $10.0", "Plan"); }),
              "ValueError: Plan: the page states different figures ['10', '9.5']");
    EXPECT_EQ(describe([] { (void)parse::price_in("free", "Fee"); }), "ValueError: Could not parse decimal for Fee from 'free'");
    EXPECT_EQ(describe([] { (void)parse::integer_from_capture("99999999999999999999", "minimum duration"); }),
              "ValueError: minimum duration: 99999999999999999999 is too large");
    EXPECT_EQ(describe([] { (void)parse::find_table({}, {"Standard", "Advanced"}, "Storj"); }),
              "ValueError: Storj: no pricing table with columns ['Standard', 'Advanced']");

    // Figures that agree numerically are one figure, spelled as the first place states it.
    EXPECT_EQ(parse::agreeing_decimal({R"(a \$([0-9.]+))", R"(b \$([0-9.]+))"}, "a $7.990 b $7.99", "x").to_string(), "7.990");
    EXPECT_EQ(parse::price_in("$1,024./month", "x").to_string(), "1024");
    EXPECT_EQ(parse::decimal_after(R"(includes ([0-9,]+) GiB)", "INCLUDES 1,024 GiB", "x").to_string(), "1024");
}

TEST(HtmlTable, CellLookupFailsWithTheReferenceMessages) {
    const parse::HtmlDocument doc =
        parse::HtmlDocument::parse("<table><tr><th></th><th>Pay as You Go</th></tr><tr><td>Price per TB</td></tr>"
                                   "<tr><td>Short</td><td>x</td></tr></table>");
    const std::vector<parse::HtmlTable> tables = doc.tables();
    ASSERT_EQ(tables.size(), 1u);
    const parse::HtmlTable& table = tables.front();
    EXPECT_EQ(table.cell("SHORT", "pay as you go"), "x");
    const auto describe = [&](std::string_view row, std::string_view header) -> std::string {
        try {
            (void)table.cell(row, header);
        } catch (const ParseError& error) {
            return error.describe();
        }
        return "no error";
    };
    EXPECT_EQ(describe("Price per TB", "Pay as You Go"), "ValueError: table has no 'Price per TB' row");  // one cell: skipped
    EXPECT_EQ(describe("Short", "RCS"), "ValueError: table has no 'RCS' column (columns: ['', 'Pay as You Go'])");
}

TEST(HtmlDocument, FreesDeepTreesWithoutRecursionAndCapsInput) {
    std::string deep;
    for (int i = 0; i < 5000; ++i) deep += "<i>";
    deep += "core";
    EXPECT_EQ(parse::HtmlDocument::parse(deep).text(), "core");
    EXPECT_THROW((void)parse::HtmlDocument::parse(std::string(parse::kMaxHtmlBytes + 1, ' ')), ParseError);
}

TEST(HtmlDocument, AbandonsAParseThatExceedsItsMemoryLimit) {
    // Gumbo is stopped mid-parse (longjmp out of its allocator) and every block it held is freed.
    const std::string page = test::read_fixture("wasabi.html");
    try {
        (void)parse::HtmlDocument::parse(page, 4096);
        FAIL() << "parsed";
    } catch (const ParseError& error) {
        EXPECT_EQ(error.describe(), "ValueError: HTML page exceeds the parser's 4096-byte memory limit");
    }
    EXPECT_FALSE(parse::HtmlDocument::parse(page).text().empty());  // and the next parse is unaffected
}

TEST(FlatText, ReadsMarkdownAsStrictUtf8AndHtmlThroughTheTree) {
    EXPECT_EQ(parse::flat_text("a\n\n b \tc"), "a b c");
    EXPECT_EQ(parse::flat_text("<HTML><p>$<span>6.95</span>/TB</p>"), "$ 6.95 /TB");
    EXPECT_FALSE(parse::looks_like_html(std::string(4096, ' ') + "<html>"));
    EXPECT_THROW((void)parse::flat_text("plain \xff text"), ParseError);
}

}  // namespace
}  // namespace vh::pricebot
