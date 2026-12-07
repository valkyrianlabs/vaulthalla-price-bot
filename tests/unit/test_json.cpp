// Copyright (c) 2026 Valkyrian Labs LLC
#include "goldens.hpp"
#include "pricebot/json.hpp"

#include <gtest/gtest.h>

#include <string>

namespace vh::pricebot {
namespace {

TEST(StableJson, ReproducesThePublishersBytesForEveryCharacterClass) {
    // stable_json_bytes output (tests/goldens/regenerate.py, json_escapes): control characters, quote, backslash,
    // slash, DEL, non-ASCII, U+2028/U+2029, an astral character, key order with non-ASCII keys, integer limits.
    const std::string bytes = test::read_golden("json-escapes.json");
    const json::Value value = json::parse(bytes);
    EXPECT_EQ(value.at("s").get<std::string>().size(), 52u);
    EXPECT_EQ(json::artifact_bytes(value), bytes);
}

TEST(StableJson, WritesCompactSortedOutput) {
    json::Value value = json::Value::object();
    value["zeta"] = 1;
    value["alpha"] = json::Value::array({true, nullptr, "x"});
    value["Beta"] = json::Value::object();
    EXPECT_EQ(json::dump(value), R"({"Beta":{},"alpha":[true,null,"x"],"zeta":1})");
    EXPECT_EQ(json::artifact_bytes(value), json::dump(value) + "\n");
    EXPECT_EQ(json::dump(json::Value("\x01\x1f")), R"("\u0001\u001f")");
}

TEST(StableJson, RefusesFloatsInBothDirections) {
    EXPECT_THROW(static_cast<void>(json::parse(R"({"rate":0.015})")), json::JsonError);
    EXPECT_THROW(static_cast<void>(json::parse(R"({"rate":1e3})")), json::JsonError);
    EXPECT_THROW(static_cast<void>(json::parse("18446744073709551616")), json::JsonError);  // beyond uint64: a float
    EXPECT_THROW(static_cast<void>(json::dump(json::Value(0.5))), json::JsonError);
    EXPECT_THROW(static_cast<void>(json::dump(json::Value::object({{"a", {1, 2.5}}}))), json::JsonError);
}

TEST(StableJson, RefusesDuplicateKeys) {
    EXPECT_THROW(static_cast<void>(json::parse(R"({"a":1,"a":2})")), json::JsonError);
    EXPECT_THROW(static_cast<void>(json::parse(R"({"x":{"a":1,"b":2,"a":1}})")), json::JsonError);
    EXPECT_NO_THROW(static_cast<void>(json::parse(R"({"x":{"a":1},"y":{"a":1}})")));
}

TEST(StableJson, RefusesMalformedDocuments) {
    for (const char* text : {"", "{", "{}{}", "{} x", R"({"a":1,})", "[1,]", "{'a':1}", "nul", R"("\ud800")",
                             "\"\xff\"", "\"\xc0\xaf\"", "// c\n{}", "[01]"}) {
        EXPECT_THROW(static_cast<void>(json::parse(text)), json::JsonError) << text;
    }
    EXPECT_NO_THROW(static_cast<void>(json::parse(" {\"a\" : [ 1 , 2 ] }\n")));
}

TEST(StableJson, RefusesInvalidUtf8BuiltInCode) {
    EXPECT_THROW(static_cast<void>(json::dump(json::Value("\xed\xa0\x80"))), json::JsonError);  // a surrogate
    EXPECT_THROW(static_cast<void>(json::dump(json::Value("\xe0\x80\xaf"))), json::JsonError);  // overlong
    EXPECT_THROW(static_cast<void>(json::dump(json::Value("\xf4\x90\x80\x80"))), json::JsonError);  // > U+10FFFF
    EXPECT_THROW(static_cast<void>(json::dump(json::Value("ab\xc3"))), json::JsonError);  // truncated
    json::Value bad_key = json::Value::object();
    bad_key["\xff"] = 1;
    EXPECT_THROW(static_cast<void>(json::dump(bad_key)), json::JsonError);
    EXPECT_EQ(json::dump(json::Value("\xf4\x8f\xbf\xbf")), "\"\xf4\x8f\xbf\xbf\"");  // U+10FFFF itself
}

TEST(StableJson, BoundsNesting) {
    EXPECT_NO_THROW(static_cast<void>(json::parse(std::string(64, '[') + std::string(64, ']'))));
    EXPECT_THROW(static_cast<void>(json::parse(std::string(65, '[') + std::string(65, ']'))), json::JsonError);
}

}  // namespace
}  // namespace vh::pricebot
