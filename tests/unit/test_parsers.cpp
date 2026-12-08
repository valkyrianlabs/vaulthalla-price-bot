// Copyright (c) 2026 Valkyrian Labs LLC
//
// Every parser against the Python reference: each real-source fixture (tests/fixtures/providers/: the five pricing
// pages and the AWS offer snapshot) must give the profiles the reference's build_profiles gives for it, byte for byte
// through the stable JSON, the manual providers their manual_profiles, and every variant and broken source in
// cases.json the same profiles or the same "<Type>: <message>" error.
#include "parse_support.hpp"
#include "pricebot/parse/html.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/scrape.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace vh::pricebot {
namespace {

using parse::InProcessParser;

const std::vector<std::string> kProviders{"backblaze-b2", "cloudflare-r2", "wasabi", "digitalocean-spaces", "storj"};
const std::vector<std::string> kManualProviders{"minio", "ceph", "other"};

std::string fixture_of(const std::string& provider) {
    return test::read_parser_golden("inputs.json").at("fixtures").at(provider).at("fixture").get<std::string>();
}

ParseInputs inputs_of(const std::string& provider) {
    const std::string sha = test::read_parser_golden("inputs.json").at("fixtures").at(provider).at("sha256").get<std::string>();
    return test::parse_inputs(sha);
}

TEST(Parsers, HandleEveryProviderInTheReferenceOrder) {
    // price_bot/providers/__init__.py, all_fetchers()
    const std::vector<std::string> expected{"aws-s3", "cloudflare-r2", "wasabi", "backblaze-b2", "digitalocean-spaces",
                                            "storj", "minio", "ceph", "other"};
    const std::vector<std::string> keys(InProcessParser::provider_keys().begin(), InProcessParser::provider_keys().end());
    EXPECT_EQ(keys, expected);
    ASSERT_EQ(InProcessParser::providers().size(), expected.size());
    for (const parse::ProviderEntry& entry : InProcessParser::providers()) {
        const bool manual = std::find(kManualProviders.begin(), kManualProviders.end(), entry.key) != kManualProviders.end();
        EXPECT_EQ(entry.requires_fetch, !manual) << entry.key;
        EXPECT_EQ(entry.max_payload_bytes == 0, manual) << entry.key;
    }
    EXPECT_EQ(InProcessParser::providers().front().display_name, "AWS S3");
    EXPECT_EQ(InProcessParser::providers().back().display_name, "Other S3-compatible");
}

TEST(Parsers, EveryFixtureGivesTheReferenceProfilesByteForByte) {
    const InProcessParser parser;
    std::vector<std::string> fetched = kProviders;
    fetched.push_back("aws-s3");
    for (const std::string& provider : fetched) {
        SCOPED_TRACE(provider);
        const std::string payload = test::read_fixture(fixture_of(provider));
        const std::vector<RatingProfile> profiles = parser.parse(provider, payload, inputs_of(provider));
        EXPECT_EQ(test::profiles_bytes(profiles), test::read_golden("parsers/" + provider + ".profiles.json"));
    }
}

TEST(Parsers, ManualProvidersGiveTheReferenceProfiles) {
    // Nothing to fetch or parse: an empty payload gives manual_profiles(catalog_version), any payload is refused.
    const InProcessParser parser;
    const ParseInputs inputs = test::parse_inputs("ignored");
    for (const std::string& provider : kManualProviders) {
        SCOPED_TRACE(provider);
        EXPECT_EQ(test::profiles_bytes(parser.parse(provider, "", inputs)),
                  test::read_golden("parsers/" + provider + ".profiles.json"));
        try {
            (void)parser.parse(provider, "{}", inputs);
            ADD_FAILURE() << "parsed a payload";
        } catch (const ParseError& error) {
            EXPECT_EQ(error.describe(), "RuntimeError: " + provider + " has no price list to parse");
        }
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
    // disagreeing card and lost sentinel, DigitalOcean's cold section, Storj's overview page; AWS's decoy SKUs, wrong
    // region, ambiguous SKU, unit drift and legacy snapshots), each provider's broken page, and further disagreeing
    // figures, wrong units, missing rows, SKUs, prices and tiers, malformed snapshots and invalid bytes.
    const InProcessParser parser;
    const json::Value cases = test::read_parser_golden("cases.json");
    ASSERT_GE(cases.size(), 45u);
    for (const json::Value& c : cases) {
        const std::string name = c.at("name").get<std::string>();
        SCOPED_TRACE(name);
        std::string payload = c.contains("bundle")        ? test::aws_bundle(c.at("bundle"))
                              : c.at("fixture").is_null() ? c.at("payload").get<std::string>()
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
                const std::string expected = c.at("error").get<std::string>();
                if (expected.starts_with("JSONDecodeError: ")) {
                    // Python's json and this reader word syntax errors differently; the type is what is kept.
                    EXPECT_EQ(error.type(), "JSONDecodeError");
                } else {
                    EXPECT_EQ(error.describe(), expected);
                }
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
        (void)parser.parse("s3-somewhere", "{}", test::parse_inputs("x"));
        FAIL() << "parsed";
    } catch (const ParseError& error) {
        EXPECT_EQ(error.describe(), "ValueError: no parser for provider s3-somewhere");
    }
}

TEST(Parsers, RefuseAnOversizedPage) {
    const InProcessParser parser;
    const std::string page = "<html><body>" + std::string(parse::kMaxHtmlBytes, 'x') + "</body></html>";
    EXPECT_THROW((void)parser.parse("backblaze-b2", page, test::parse_inputs("x")), ParseError);
}

TEST(Parsers, RefuseAnOversizedAwsSnapshot) {
    // Refused on size alone, before any JSON is read.
    const InProcessParser parser;
    const std::string snapshot(InProcessParser::kMaxAwsSnapshotBytes + 1, '[');
    try {
        (void)parser.parse("aws-s3", snapshot, test::parse_inputs("x"));
        FAIL() << "parsed";
    } catch (const ParseError& error) {
        EXPECT_EQ(error.describe(), "ValueError: pricing source of 2097153 bytes exceeds the 2097152-byte limit for aws-s3");
    }
}

TEST(Parsers, AwsPricesNeverPassThroughADouble) {
    // A JSON number with a fraction or exponent anywhere in the snapshot is refused rather than read as a double, and
    // a price beyond a double's precision comes through digit for digit.
    const InProcessParser parser;
    const ParseInputs inputs = test::parse_inputs("x");
    const std::string snapshot = test::read_fixture("aws_s3.json");
    const std::string with_float = test::replace_bytes(snapshot, R"("USD": "0.0230000000")", R"("USD": 0.023)", 1);
    ASSERT_NE(with_float, snapshot);
    try {
        (void)parser.parse("aws-s3", with_float, inputs);
        FAIL() << "parsed";
    } catch (const ParseError& error) {
        EXPECT_EQ(error.type(), "JSONDecodeError");
    }
    const std::string precise = test::replace_bytes(snapshot, R"("USD": "0.0230000000")", R"("USD": "0.02300000000000000123456789")", -1);
    const std::vector<RatingProfile> profiles = parser.parse("aws-s3", precise, inputs);
    const json::Value eu_west = to_json(profiles.at(2));  // eu-west-1 standard, priced like us-east-1
    ASSERT_EQ(eu_west.at("profile_id").get<std::string>(), "aws-s3/eu-west-1/standard");
    EXPECT_EQ(eu_west.at("meters").at("storage").at("tiers").at(0).at("rate").get<std::string>(), "0.02300000000000000123456789");
}

// The fields the AWS parser reads: everything else is dropped from the snapshot the mutation test works on.
json::Value aws_read_fields_only(const json::Value& value) {
    static const std::set<std::string> unread{
        "appliesTo", "availability", "description", "durability", "effectiveDate", "formatVersion", "fromLocation",
        "fromLocationType", "group", "groupDescription", "location", "locationType", "offerTermCode", "operation",
        "rateCode", "servicecode", "servicename", "sku", "storageClass", "termAttributes", "toLocationType",
        "toRegionCode", "volumeType"};
    if (!value.is_object()) return value;
    json::Value out = json::Value::object();
    for (const auto& [key, item] : value.items())
        if (!unread.contains(key)) out[key] = aws_read_fields_only(item);
    return out;
}

TEST(Parsers, SurviveMalformedAwsSnapshots) {
    // Nodes of a one-region snapshot (cut to the fields the parser reads) replaced, in turn, by values of every JSON
    // type: each either parses or throws ParseError, never anything else (and, under the sanitizers, never reads out
    // of bounds). Every third node, to stay fast in a debug build.
    const json::Value full = json::parse(test::read_fixture("aws_s3.json"));
    json::Value one_region = {{"format", full.at("format")}, {"regions", {{"us-east-1", aws_read_fields_only(full.at("regions").at("us-east-1"))}}}};
    const ParseInputs inputs = test::parse_inputs("x");
    ASSERT_EQ(parse::aws_s3_profiles(json::dump(one_region), inputs).size(), 2u);
    const std::vector<json::Value> replacements{nullptr, 0, true, "", "x", json::Value::array({"a"}), json::Value::object()};
    std::set<std::string> pointers;  // every leaf and every object or array above one, by JSON pointer
    // Named, not iterated as a temporary: before C++23's lifetime extension in range-for (not in GCC 14), items() of a
    // temporary outlives the value it refers to.
    const json::Value flat = one_region.flatten();
    for (const auto& [pointer, leaf] : flat.items()) {
        for (json::Value::json_pointer at(pointer); !at.empty(); at = at.parent_pointer()) pointers.insert(at.to_string());
    }
    std::size_t attempts = 0;
    std::size_t index = 0;
    for (const std::string& pointer_text : pointers) {
        if (index++ % 3 != 0) continue;
        const json::Value::json_pointer pointer(pointer_text);
        for (const json::Value& replacement : replacements) {
            json::Value mutated = one_region;
            mutated[pointer] = replacement;
            ++attempts;
            try {
                (void)parse::aws_s3_profiles(json::dump(mutated), inputs);
            } catch (const ParseError&) {
            }
        }
    }
    EXPECT_GT(attempts, 200u);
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
    std::vector<std::string> fetched = kProviders;
    fetched.push_back("aws-s3");
    for (const std::string& provider : fetched) {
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
    pages.push_back(std::string(10000, '[') + std::string(10000, ']'));
    pages.push_back("{\"format\": \"vaulthalla.aws-s3-offer-extract.v1\", \"regions\": {\"a\": " + std::string(100, '{'));
    for (const std::string& page : pages)
        for (const std::string& provider : fetched) attempt(provider, page);
}

}  // namespace
}  // namespace vh::pricebot
