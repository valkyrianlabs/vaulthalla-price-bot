// Copyright (c) 2026 Valkyrian Labs LLC
//
// The AWS fetch path against the reference: trim_offer over the raw offer fixtures (aws-trim.json, written by
// tests/goldens/regenerate.py) through the streaming SAX trimmer, the bundle built from per-region downloads, the
// bounds on what the trimmer builds, and the per-region validation that stops a drifted fetch early.
#include "p2_support.hpp"
#include "pricebot/aws_offers.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parser.hpp"
#include "pricebot/refresh.hpp"
#include "pricebot/state.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <sstream>

namespace vh::pricebot {
namespace {

using test::TempDir;

std::filesystem::path offer_fixture(const std::string& name) { return test::fixtures_dir().parent_path() / "aws_offers" / name; }

json::Value trim_text(const std::string& text, std::string_view region = "us-east-1", std::string_view url = "") {
    std::istringstream in(text);
    return aws::trim_offer(in, region, url);
}

std::string error_of(const std::string& text) {
    try {
        (void)trim_text(text);
    } catch (const ParseError& error) {
        return error.describe();
    }
    return "";
}

TEST(AwsTrim, MatchesTheReferenceOnTheRawOffers) {
    const json::Value cases = json::parse(test::read_golden("aws-trim.json"));
    ASSERT_EQ(cases.size(), 6u);
    for (const json::Value& c : cases) {
        if (c.contains("error")) {
            EXPECT_EQ(error_of(json::dump(c.at("offer"))), c.at("error").get<std::string>());
            continue;
        }
        const std::string name = c.at("fixture").get<std::string>();
        SCOPED_TRACE(name + " " + c.at("region").get<std::string>());
        std::ifstream in(offer_fixture(name), std::ios::binary);
        const json::Value trimmed = aws::trim_offer(in, c.at("region").get<std::string>(), c.at("url").get<std::string>());
        EXPECT_EQ(json::artifact_bytes(trimmed), json::artifact_bytes(c.at("trimmed")));
    }
}

TEST(AwsTrim, ReadsTermsThatComeBeforeTheProducts) {
    // json.load does not care about key order; neither may the streaming trimmer (it reads the file again).
    const json::Value offer = json::parse(test::read_file(offer_fixture("AmazonS3-us-east-1.json")));
    std::string reordered = "{\"terms\":" + json::dump(offer.at("terms")) + ",\"products\":" + json::dump(offer.at("products"));
    for (const char* key : {"formatVersion", "offerCode", "version", "publicationDate"})
        reordered += ",\"" + std::string(key) + "\":" + json::dump(offer.at(key));
    reordered += "}";
    std::ifstream in(offer_fixture("AmazonS3-us-east-1.json"), std::ios::binary);
    EXPECT_EQ(json::dump(trim_text(reordered)), json::dump(aws::trim_offer(in, "us-east-1", "")));
}

TEST(AwsTrim, RepeatedKeysReadAsJsonLoadReadsThem) {
    // The last value wins: the first, matching product is replaced by a decoy and dropped.
    const std::string text =
        R"({"offerCode":"AmazonS3","products":{"A":{"productFamily":"Storage","attributes":{"regionCode":"us-east-1",)"
        R"("usagetype":"TimedStorage-ByteHrs"}},"A":{"productFamily":"Decoy"}},"terms":{"OnDemand":{"A":{}}}})";
    const json::Value trimmed = trim_text(text);
    EXPECT_TRUE(trimmed.at("products").empty());
    EXPECT_TRUE(trimmed.at("terms").at("OnDemand").empty());
    EXPECT_TRUE(trimmed.at("formatVersion").is_null());
}

TEST(AwsTrim, FailsWhereTheReferenceFails) {
    EXPECT_EQ(error_of("[]"), "AttributeError: 'list' object has no attribute 'get'");
    EXPECT_EQ(error_of(R"({"offerCode":"AmazonS3","products":[]})"), "AttributeError: 'list' object has no attribute 'items'");
    EXPECT_EQ(error_of(R"({"offerCode":"AmazonS3","products":{"A":[]}})"),
              "AttributeError: 'list' object has no attribute 'get'");
    EXPECT_EQ(error_of(R"({"offerCode":"AmazonS3","products":{"A":{"productFamily":"Storage","attributes":)"
                       R"({"regionCode":"us-east-1","usagetype":5}}}})"),
              "TypeError: expected string or bytes-like object, got 'int'");
    EXPECT_EQ(error_of(R"({"offerCode":null})"), "OfferExtractionError: unexpected AWS offerCode None");
    EXPECT_EQ(error_of(R"({})"), "OfferExtractionError: unexpected AWS offerCode None");
    EXPECT_TRUE(error_of(R"({"offerCode":"AmazonS3","products":{)").starts_with("JSONDecodeError: "));
    // Prices are decimal strings; a float where something is kept is refused, elsewhere ignored.
    EXPECT_TRUE(error_of(R"({"offerCode":"AmazonS3","products":{"A":{"productFamily":1.5}}})")
                    .starts_with("OfferExtractionError: AWS offer has a non-integer number 1.5"));
    EXPECT_EQ(trim_text(R"({"offerCode":"AmazonS3","disclaimer":2.5})").at("products").size(), 0u);
}

TEST(AwsTrim, BoundsWhatItBuilds) {
    std::string huge = R"({"offerCode":"AmazonS3","products":{"A":{"attributes":{)";
    for (std::size_t i = 0; i <= aws::kMaxCapturedValues; ++i) huge += (i ? ",\"k" : "\"k") + std::to_string(i) + "\":\"v\"";
    huge += "}}}}";
    EXPECT_EQ(error_of(huge), "OfferExtractionError: AWS offer product A holds more than 4096 JSON values; not a Price List entry");

    std::string many = R"({"offerCode":"AmazonS3","products":{)";
    for (std::size_t i = 0; i <= aws::kMaxKeptSkus; ++i)
        many += (i ? ",\"S" : "\"S") + std::to_string(i) +
                R"(":{"productFamily":"Storage","attributes":{"regionCode":"us-east-1","usagetype":"TimedStorage-ByteHrs"}})";
    many += "}}";
    EXPECT_EQ(error_of(many), "OfferExtractionError: AWS offer AmazonS3 keeps more than 256 SKUs for us-east-1");
}

TEST(AwsBundle, DownloadsTrimsAndValidatesEveryRegion) {
    TempDir dir;
    test::FakeWeb web;
    test::FakeClock clock;
    std::vector<std::string> validated;
    const std::string bundle = aws::fetch_bundle(web, clock, dir.path(), "2026-12-07T12:00:00Z",
                                                 [&](std::string_view region, std::string_view snapshot) {
                                                     validated.emplace_back(region);
                                                     EXPECT_TRUE(json::parse(snapshot).at("regions").contains(std::string(region)));
                                                 });
    EXPECT_EQ(validated, (std::vector<std::string>{"us-east-1", "us-east-2", "us-west-2", "eu-west-1", "eu-central-1"}));
    EXPECT_EQ(web.requests.size(), 10u);
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(dir.path()), {}), 0) << "temporary offer files left";
    // The fixture snapshot is already trimmed: trimming it again changes nothing but retrieved_at.
    json::Value expected = json::parse(test::read_file(test::fixtures_dir() / "aws_s3.json"));
    expected["retrieved_at"] = "2026-12-07T12:00:00Z";
    EXPECT_EQ(bundle, json::artifact_bytes(expected));
}

TEST(AwsBundle, ADriftedRegionFailsTheFetchBeforeTheNextRegion) {
    TempDir dir;
    test::FakeWeb web;
    test::FakeClock clock;
    std::string& offer = web.pages.at(sources::aws_offer_url("AmazonS3", "us-east-2"));
    for (std::size_t at; (at = offer.find("\"unit\":\"Requests\"")) != std::string::npos;)
        offer.replace(at, std::string_view("\"unit\":\"Requests\"").size(), "\"unit\":\"Requests-1K\"");
    const parse::InProcessParser parser;
    FileStateStore state(dir / "state");
    const RefreshReport report = refresh({web, parser, state, clock, dir.path()}, {"aws-s3"});
    ASSERT_EQ(report.providers.size(), 1u);
    EXPECT_EQ(report.providers[0].outcome, RefreshOutcome::failed);
    EXPECT_TRUE(report.providers[0].error.starts_with("OfferExtractionError: unexpected unit 'Requests-1K' for us-east-2"))
        << report.providers[0].error;
    EXPECT_EQ(web.requests.size(), 4u);  // us-east-1 and us-east-2, nothing after
}

}  // namespace
}  // namespace vh::pricebot
