// Copyright (c) 2026 Valkyrian Labs LLC
//
// The one test that touches the network, skipped unless PRICE_BOT_LIVE_TESTS=1: the libcurl transport fetches a real
// pricing page and its parser reads it. Never part of a default run or of CI.
#include "pricebot/host/curl_transport.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/sources.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

namespace vh::pricebot {
namespace {

TEST(Live, CurlFetchesARealPricingPage) {
    const char* enabled = std::getenv("PRICE_BOT_LIVE_TESTS");
    if (enabled == nullptr || std::string(enabled) != "1") GTEST_SKIP() << "set PRICE_BOT_LIVE_TESTS=1 to run";
    host::CurlTransport transport;
    const SystemClock clock;
    const sources::Source& storj = *sources::find("storj");
    const sources::Fetched page = sources::fetch_bytes(transport, clock, storj.url, sources::kPageLimits);
    EXPECT_EQ(page.info.http_status, 200);
    EXPECT_GT(page.body.size(), 1000u);
    const parse::InProcessParser parser;
    const auto profiles = parser.parse("storj", page.body, {"2026-12-07T12:00:00Z", "live", "live"});
    EXPECT_EQ(profiles.size(), 2u);
    // A URL that is not a compiled-in source is refused before any request.
    const auto refused = transport.get("https://example.com/", sources::kPageLimits, [](std::string_view) { return true; });
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().kind, FetchFailure::Kind::not_allowed);
}

}  // namespace
}  // namespace vh::pricebot
