// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <compare>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace vh::pricebot {

// A malformed decimal string, or an operation whose exact result this type does not produce.
class DecimalError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// An exact decimal number, held and printed the way Python's decimal.Decimal holds and prints one: a sign, a
// coefficient (decimal digits) and an exponent, value = (-1)^sign * coefficient * 10^exponent. No binary floating
// point is involved anywhere.
//
// The representation is significant, as in Python: "0.80" and "0.8" compare equal but print differently, and every
// published rate is a decimal string whose exact digits are signed. parse() followed by to_string() reproduces
// str(Decimal(text)) for every text parse() accepts.
//
// Arithmetic covers what the reference normalizer does, with Python's results (default context: 28 significant
// digits, ROUND_HALF_EVEN). An operation whose result Python would have to round throws instead of rounding, so a
// rate is never silently changed.
class Decimal {
public:
    // Zero ("0").
    Decimal() = default;

    // Python's decimal syntax, finite numbers only: [+-] digits [. digits] [(e|E) [+-] digits], or a leading ".".
    // Rejects what Python would also accept but no price page should produce: surrounding whitespace, underscores,
    // non-ASCII digits, NaN and Infinity. Throws DecimalError.
    static Decimal parse(std::string_view text);

    static Decimal from_integer(std::int64_t value);

    // str(Decimal): plain notation, or scientific ("1E+3", "0E-10") where Python uses it.
    [[nodiscard]] std::string to_string() const;

    // format(Decimal, "f"): always plain notation ("1000", "0.0000004").
    [[nodiscard]] std::string to_plain_string() const;

    // Decimal.normalize(): trailing zeros stripped, zero becomes "0" (sign kept: "-0").
    [[nodiscard]] Decimal normalized() const;

    // a * b, exponent the sum of the operands' (Python's multiplication). Throws if the product has more than 28
    // significant digits.
    [[nodiscard]] Decimal operator*(const Decimal& other) const;

    // a / b where b is a power of ten (±10^k in any form: "1000", "1E+3", "1000.0", "0.1"), with Python's result
    // and exponent ("6.95" / "1000" = "0.00695", "6.00" / "1000" = "0.006"). Any other divisor throws: the
    // reference only divides by powers of ten (per-request to per-1,000, TB to GB), and those quotients are exact.
    [[nodiscard]] Decimal divided_by(const Decimal& divisor) const;

    // value == value.to_integral_value()
    [[nodiscard]] bool is_integral() const;

    // int(value): truncates toward zero. Throws if the result does not fit in int64.
    [[nodiscard]] std::int64_t to_integer() const;

    [[nodiscard]] bool is_zero() const { return digits_ == "0"; }
    [[nodiscard]] bool is_negative() const { return negative_; }

    // The representation: coefficient digits (no leading zeros; "0" for zero) and exponent.
    [[nodiscard]] const std::string& coefficient() const { return digits_; }
    [[nodiscard]] std::int64_t exponent() const { return exponent_; }

    // Same digits, exponent and sign: "0.80" is not identical to "0.8".
    [[nodiscard]] bool identical(const Decimal& other) const {
        return negative_ == other.negative_ && digits_ == other.digits_ && exponent_ == other.exponent_;
    }

    // Numeric comparison, as Python compares Decimals: 0 == -0, "7.99" == "7.990".
    friend bool operator==(const Decimal& a, const Decimal& b) { return a.compare(b) == 0; }
    friend std::weak_ordering operator<=>(const Decimal& a, const Decimal& b) {
        const int c = a.compare(b);
        return c < 0 ? std::weak_ordering::less : c > 0 ? std::weak_ordering::greater : std::weak_ordering::equivalent;
    }

private:
    Decimal(bool negative, std::string digits, std::int64_t exponent);
    [[nodiscard]] int compare(const Decimal& other) const;

    bool negative_{false};
    std::string digits_{"0"};
    std::int64_t exponent_{0};
};

}  // namespace vh::pricebot
