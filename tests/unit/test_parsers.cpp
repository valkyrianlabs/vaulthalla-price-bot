// Copyright (c) 2026 Valkyrian Labs LLC
//
// The five page parsers against the Python reference: each real-page fixture (tests/fixtures/providers/) must give
// the profiles the reference's build_profiles gives for it, byte for byte through the stable JSON, and every variant
// and broken page in cases.json the same profiles or the same "<Type>: <message>" error.
#include "parse_support.hpp"
#include "pricebot/parse/html.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/scrape.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

namespace vh::pricebot {
namespace {

using parse::InProcessParser;

const std::vector<std::string> kProviders{"backblaze-b2", "cloudflare-r2", "wasabi", "digitalocean-spaces", "storj"};

std::string fixture_of(const std::string& provider) {
    return test::read_parser_golden("inputs.json").at("fixtures").at(provider).at("fixture").get<std::string>();
}

ParseInputs inputs_of(const std::string& provider) {
    const std::string sha = test::read_parser_golden("inputs.json").at("fixtures").at(provider).at("sha256").get<std::string>();
    return test::parse_inputs(sha);
}

TEST(Parsers, HandleTheFivePageProviders) {
    std::vector<std::string> keys(InProcessParser::provider_keys().begin(), InProcessParser::provider_keys().end());
    std::vector<std::string> expected = kProviders;
    std::sort(keys.begin(), keys.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(keys, expected);
}

TEST(Parsers, EveryFixtureGivesTheReferenceProfilesByteForByte) {
    const InProcessParser parser;
    for (const std::string& provider : kProviders) {
        SCOPED_TRACE(provider);
        const std::string payload = test::read_fixture(fixture_of(provider));
        const std::vector<RatingProfile> profiles = parser.parse(provider, payload, inputs_of(provider));
        EXPECT_EQ(test::profiles_bytes(profiles), test::read_golden("parsers/" + provider + ".profiles.json"));
    }
}

TEST(Parsers, TheParseUtilitiesReadEveryFixtureAsTheReferenceDoes) {
    // flat_text for every fixture; for the HTML ones also the unflattened get_text() and every table.
    for (const std::string& provider : kProviders) {
        SCOPED_TRACE(provider);
        const std::string payload = test::read_fixture(fixture_of(provider));
        json::Value out = json::Value::object();
        out["flat_text"] = parse::flat_text(payload);
        if (parse::looks_like_html(payload)) {
            const parse::HtmlDocument doc = parse::HtmlDocument::parse(payload);
            out["html_text"] = doc.text();
            json::Value tables = json::Value::array();
            for (const parse::HtmlTable& table : doc.tables()) {
                json::Value rows = json::Value::object();
                for (const auto& [label, cells] : table.rows) rows[label] = cells;
                tables.push_back({{"headers", table.headers}, {"rows", rows}});
            }
            out["tables"] = tables;
        } else {
            out["html_text"] = nullptr;
            out["tables"] = nullptr;
        }
        EXPECT_EQ(json::artifact_bytes(out), test::read_golden("parsers/" + provider + ".text.json"));
    }
}

TEST(Parsers, VariantsAndBrokenPagesMatchTheReference) {
    // The reference's own parser tests (B2's Overdrive card, R2's charged egress and missing table, Wasabi's
    // disagreeing card and lost sentinel, DigitalOcean's cold section, Storj's overview page), each provider's broken
    // page, and further disagreeing figures, wrong units, missing rows and invalid bytes.
    const InProcessParser parser;
    const json::Value cases = test::read_parser_golden("cases.json");
    ASSERT_GE(cases.size(), 20u);
    for (const json::Value& c : cases) {
        const std::string name = c.at("name").get<std::string>();
        SCOPED_TRACE(name);
        std::string payload = c.at("fixture").is_null() ? c.at("payload").get<std::string>()
                                                         : test::read_fixture(c.at("fixture").get<std::string>());
        for (const json::Value& r : c.at("replacements")) {
            const json::Value& replacement = r.at("new");
            const std::string with = replacement.contains("hex") ? test::from_hex(replacement.at("hex").get<std::string>())
                                                                 : replacement.at("text").get<std::string>();
            const std::string replaced = test::replace_bytes(payload, r.at("old").get<std::string>(), with, r.at("count").get<long>());
            ASSERT_NE(replaced, payload) << "replacement not found";
            payload = replaced;
        }
        const ParseInputs inputs = test::parse_inputs(c.at("sha256").get<std::string>());
        const std::string provider = c.at("provider").get<std::string>();
        if (c.contains("error")) {
            try {
                (void)parser.parse(provider, payload, inputs);
                ADD_FAILURE() << "parsed, expected " << c.at("error").get<std::string>();
            } catch (const ParseError& error) {
                EXPECT_EQ(error.describe(), c.at("error").get<std::string>());
            }
        } else {
            const std::vector<RatingProfile> profiles = parser.parse(provider, payload, inputs);
            EXPECT_EQ(test::profiles_bytes(profiles), json::artifact_bytes(c.at("profiles")));
        }
    }
}

TEST(Parsers, RefuseAnUnknownProvider) {
    const InProcessParser parser;
    try {
        (void)parser.parse("aws-s3", "{}", test::parse_inputs("x"));
        FAIL() << "parsed";
    } catch (const ParseError& error) {
        EXPECT_EQ(error.describe(), "ValueError: no page parser for provider aws-s3");
    }
}

TEST(Parsers, RefuseAnOversizedPage) {
    const InProcessParser parser;
    const std::string page = "<html><body>" + std::string(parse::kMaxHtmlBytes, 'x') + "</body></html>";
    EXPECT_THROW((void)parser.parse("backblaze-b2", page, test::parse_inputs("x")), ParseError);
}

TEST(Parsers, SurviveMalformedAndHostilePages) {
    // Every fixture cut short at many points (for its own parser), deep nesting, nested tables and arbitrary bytes (for
    // every parser): each either parses or throws ParseError, never anything else (and, under the sanitizers, never
    // reads out of bounds).
    const InProcessParser parser;
    const ParseInputs inputs = test::parse_inputs("x");
    const auto attempt = [&](const std::string& provider, const std::string& page) {
        try {
            (void)parser.parse(provider, page, inputs);
        } catch (const ParseError&) {
        }
    };
    for (const std::string& provider : kProviders) {
        const std::string payload = test::read_fixture(fixture_of(provider));
        for (std::size_t cut = 0; cut < payload.size(); cut += std::max<std::size_t>(1, payload.size() / 11))
            attempt(provider, payload.substr(0, cut));
    }
    std::vector<std::string> pages;
    std::string deep = "<html><body>";
    for (int i = 0; i < 500; ++i) deep += "<div><span>";
    pages.push_back(deep + "Backblaze B2");
    std::string tables = "<html><body>";
    for (int i = 0; i < 100; ++i) tables += "<table><tr><td>a</td><td>";
    pages.push_back(tables);
    std::string noise;
    for (int i = 0; i < 4096; ++i) noise += static_cast<char>((i * 7919 + 13) % 256);
    pages.push_back(noise);
    pages.push_back("<html>" + noise);
    pages.push_back("<html><body><div>a<td x='>'>b<tr y=\"c\nd<caption>");
    for (const std::string& page : pages)
        for (const std::string& provider : kProviders) attempt(provider, page);
}

}  // namespace
}  // namespace vh::pricebot
