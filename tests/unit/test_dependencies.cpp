// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/parse/dependencies.hpp"
#include "pricebot/version.hpp"

#include <gtest/gtest.h>

#include <string>

namespace vh::pricebot {
namespace {

TEST(Dependencies, Pcre2IsThePinnedBuildWithoutJit) {
    const parse::RegexEngine engine = parse::regex_engine();
    EXPECT_EQ(engine.version.rfind("10.49 ", 0), 0u) << engine.version;
    EXPECT_FALSE(engine.jit);
    EXPECT_TRUE(engine.unicode);
}

TEST(Dependencies, GumboParsesHtml) {
    // html, head, body, table, tbody (implied), tr, td, td
    EXPECT_EQ(parse::html_element_count("<table><tr><td>$6.95<td>TB/month</table>"), 8u);
    EXPECT_EQ(parse::html_element_count(""), 3u);
}

TEST(Version, IsTheProjectVersion) { EXPECT_EQ(std::string(version()), "0.1.0"); }

}  // namespace
}  // namespace vh::pricebot
