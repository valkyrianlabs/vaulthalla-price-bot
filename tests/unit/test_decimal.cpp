// Copyright (c) 2026 Valkyrian Labs LLC
#include "goldens.hpp"
#include "pricebot/decimal.hpp"
#include "pricebot/json.hpp"

#include <gtest/gtest.h>

#include <compare>
#include <cstdint>
#include <limits>
#include <string>

namespace vh::pricebot {
namespace {

// Python's own answers (tests/goldens/regenerate.py, decimal_vectors).
const json::Value& vectors() {
    static const json::Value parsed = json::parse(test::read_golden("decimal-vectors.json"));
    return parsed;
}

Decimal dec(const std::string& text) { return Decimal::parse(text); }

TEST(DecimalPython, StrMatchesPython) {
    ASSERT_FALSE(vectors().at("str").empty());
    for (const auto& [text, expected] : vectors().at("str").items()) {
        EXPECT_EQ(dec(text).to_string(), expected.get<std::string>()) << "str(Decimal(\"" << text << "\"))";
    }
}

TEST(DecimalPython, PlainFormatMatchesPython) {
    for (const auto& [text, expected] : vectors().at("plain").items()) {
        EXPECT_EQ(dec(text).to_plain_string(), expected.get<std::string>()) << "format(Decimal(\"" << text << "\"), \"f\")";
    }
}

TEST(DecimalPython, DivisionByPowersOfTenMatchesPython) {
    ASSERT_FALSE(vectors().at("divide").empty());
    for (const auto& row : vectors().at("divide")) {
        const auto a = row[0].get<std::string>();
        const auto b = row[1].get<std::string>();
        EXPECT_EQ(dec(a).divided_by(dec(b)).to_string(), row[2].get<std::string>()) << a << " / " << b;
    }
}

TEST(DecimalPython, MultiplicationMatchesPython) {
    for (const auto& row : vectors().at("multiply")) {
        const auto a = row[0].get<std::string>();
        const auto b = row[1].get<std::string>();
        EXPECT_EQ((dec(a) * dec(b)).to_string(), row[2].get<std::string>()) << a << " * " << b;
    }
}

TEST(DecimalPython, NormalizeThenPlainMatchesPython) {
    // aws_offer._plain: format(value.normalize(), "f")
    for (const auto& [text, expected] : vectors().at("normalize_plain").items()) {
        EXPECT_EQ(dec(text).normalized().to_plain_string(), expected.get<std::string>()) << text;
    }
}

TEST(DecimalPython, ComparisonMatchesPython) {
    for (const auto& row : vectors().at("compare")) {
        const auto a = dec(row[0].get<std::string>());
        const auto b = dec(row[1].get<std::string>());
        const int expected = row[2].get<int>();
        const auto order = a <=> b;
        const int actual = order < 0 ? -1 : (order > 0 ? 1 : 0);
        EXPECT_EQ(actual, expected) << row[0] << " <=> " << row[1];
        EXPECT_EQ(a == b, expected == 0) << row[0] << " == " << row[1];
    }
}

TEST(DecimalPython, IntegralAndIntMatchPython) {
    for (const auto& [text, expected] : vectors().at("integral").items()) {
        const Decimal value = dec(text);
        EXPECT_EQ(value.is_integral(), expected.at("is_integral").get<bool>()) << text;
        EXPECT_EQ(value.to_integer(), expected.at("int").get<std::int64_t>()) << text;
        // digitalocean_spaces._number: str(int(v)) if v is integral else str(v)
        const std::string number = value.is_integral() ? std::to_string(value.to_integer()) : value.to_string();
        EXPECT_EQ(number, expected.at("number").get<std::string>()) << text;
    }
}

TEST(Decimal, KeepsTheRepresentationItWasGiven) {
    EXPECT_EQ(dec("0.80").to_string(), "0.80");
    EXPECT_EQ(dec("0.0060").to_string(), "0.0060");
    EXPECT_EQ(dec("0E-10").to_string(), "0E-10");
    EXPECT_TRUE(dec("0.80") == dec("0.8"));
    EXPECT_FALSE(dec("0.80").identical(dec("0.8")));
    EXPECT_TRUE(dec("0.80").identical(dec("0.80")));
    EXPECT_EQ(dec("007.50").coefficient(), "750");
    EXPECT_EQ(dec("007.50").exponent(), -2);
    EXPECT_EQ(dec("123456789012345678901234567890.123").to_string(), "123456789012345678901234567890.123");
    EXPECT_EQ(Decimal().to_string(), "0");
}

TEST(Decimal, RejectsWhatNoPricePageShouldProduce) {
    // Python accepts some of these (whitespace, underscores, NaN, Infinity, non-ASCII digits); the port does not.
    for (const char* text : {"", "+", "-", ".", "+.", "1.2.3", " 1", "1 ", "1_000", "1,000", "$1", "NaN", "nan",
                             "Infinity", "inf", "-Infinity", "sNaN", "1e", "1e+", "1E-", "e5", ".e5", "0x10", "1..2",
                             "\xd9\xa1", "1\n", "--1", "+-1"}) {
        EXPECT_THROW(static_cast<void>(dec(text)), DecimalError) << '"' << text << '"';
    }
    EXPECT_THROW(static_cast<void>(dec("1E+1000000000")), DecimalError);
    EXPECT_THROW(static_cast<void>(dec("1E-1000000000")), DecimalError);
    EXPECT_NO_THROW(static_cast<void>(dec("1E+999999999")));
}

TEST(Decimal, DividesOnlyByPowersOfTen) {
    for (const char* divisor : {"3", "2", "1000.5", "7E+3", "0.25", "11"}) {
        EXPECT_THROW(static_cast<void>(dec("1").divided_by(dec(divisor))), DecimalError) << divisor;
    }
    EXPECT_THROW(static_cast<void>(dec("1").divided_by(dec("0"))), DecimalError);
    EXPECT_THROW(static_cast<void>(dec("0").divided_by(dec("0.00"))), DecimalError);
    // 29 significant digits: Python would round the quotient.
    EXPECT_THROW(static_cast<void>(dec("12345678901234567890123456789").divided_by(dec("1000"))), DecimalError);
}

TEST(Decimal, RefusesProductsPythonWouldRound) {
    const Decimal fourteen = dec("12345678901234");
    EXPECT_EQ((fourteen * fourteen).to_string(), "152415787532374345526722756");
    // 28 digits: still exact.
    EXPECT_EQ((dec("1234567890123456") * dec("1234567890123")).to_string(), "1524157875323318763913025088");
    // 29 digits.
    EXPECT_THROW(static_cast<void>(dec("123456789012345") * dec("123456789012345")), DecimalError);
}

TEST(Decimal, IntegerConversionStaysInRange) {
    constexpr auto max = std::numeric_limits<std::int64_t>::max();
    constexpr auto min = std::numeric_limits<std::int64_t>::min();
    EXPECT_EQ(dec("9223372036854775807").to_integer(), max);
    EXPECT_EQ(dec("-9223372036854775808").to_integer(), min);
    EXPECT_EQ(dec("-9223372036854775808.99").to_integer(), min);
    EXPECT_EQ(dec("9.9E+17").to_integer(), 990000000000000000);
    EXPECT_THROW(static_cast<void>(dec("9223372036854775808").to_integer()), DecimalError);
    EXPECT_THROW(static_cast<void>(dec("-9223372036854775809").to_integer()), DecimalError);
    EXPECT_THROW(static_cast<void>(dec("1E+19").to_integer()), DecimalError);
    EXPECT_THROW(static_cast<void>(dec("1E+400").to_integer()), DecimalError);
    EXPECT_EQ(dec("1E-400").to_integer(), 0);
    EXPECT_EQ(Decimal::from_integer(min).to_string(), "-9223372036854775808");
    EXPECT_EQ(Decimal::from_integer(max).to_string(), "9223372036854775807");
    EXPECT_EQ(Decimal::from_integer(0).to_string(), "0");
    EXPECT_EQ(Decimal::from_integer(-1024).to_string(), "-1024");
}

}  // namespace
}  // namespace vh::pricebot
