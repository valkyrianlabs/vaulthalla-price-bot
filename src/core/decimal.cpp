// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/decimal.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <utility>

namespace vh::pricebot {

namespace decimal_detail {

// Python's default context: 28 significant digits, exponents within ±999999.
constexpr std::size_t kPrecision = 28;
constexpr std::int64_t kMaxExponent = 999'999;
// Exponents parse() accepts. Wide enough for any text a page could hold, narrow enough that exponent arithmetic
// (sums of two, plus digit counts) never overflows int64.
constexpr std::int64_t kMaxParsedExponent = 999'999'999;

bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::string strip_leading_zeros(std::string digits) {
    const auto first = digits.find_first_not_of('0');
    if (first == std::string::npos) return "0";
    digits.erase(0, first);
    return digits;
}

std::size_t trailing_zeros(const std::string& digits) {
    if (digits == "0") return 0;
    const auto last = digits.find_last_not_of('0');
    return digits.size() - 1 - last;
}

// Schoolbook product of two digit strings (no leading zeros).
std::string multiply_digits(const std::string& a, const std::string& b) {
    std::string result(a.size() + b.size(), '0');
    for (std::size_t i = a.size(); i-- > 0;) {
        int carry = 0;
        const int da = a[i] - '0';
        for (std::size_t j = b.size(); j-- > 0;) {
            const std::size_t k = i + j + 1;
            const int sum = (result[k] - '0') + da * (b[j] - '0') + carry;
            result[k] = static_cast<char>('0' + sum % 10);
            carry = sum / 10;
        }
        result[i] = static_cast<char>(result[i] + carry);
    }
    return strip_leading_zeros(std::move(result));
}

// Python's `intpart`/`fracpart` split for a decimal point placed `dotplace` digits from the coefficient's left.
std::string place_point(const std::string& digits, std::int64_t dotplace) {
    const auto size = static_cast<std::int64_t>(digits.size());
    if (dotplace <= 0) return "0." + std::string(static_cast<std::size_t>(-dotplace), '0') + digits;
    if (dotplace >= size) return digits + std::string(static_cast<std::size_t>(dotplace - size), '0');
    return digits.substr(0, static_cast<std::size_t>(dotplace)) + "." + digits.substr(static_cast<std::size_t>(dotplace));
}

}  // namespace decimal_detail

Decimal::Decimal(bool negative, std::string digits, std::int64_t exponent)
    : negative_(negative), digits_(std::move(digits)), exponent_(exponent) {}

Decimal Decimal::parse(std::string_view text) {
    using decimal_detail::is_digit;
    const auto fail = [&](const char* why) -> Decimal {
        throw DecimalError("invalid decimal \"" + std::string(text) + "\": " + why);
    };

    std::size_t pos = 0;
    bool negative = false;
    if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) negative = text[pos++] == '-';

    std::string integer;
    while (pos < text.size() && is_digit(text[pos])) integer += text[pos++];
    std::string fraction;
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        while (pos < text.size() && is_digit(text[pos])) fraction += text[pos++];
    }
    if (integer.empty() && fraction.empty()) return fail("no digits");

    std::int64_t exponent = 0;
    if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
        ++pos;
        bool exponent_negative = false;
        if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) exponent_negative = text[pos++] == '-';
        if (pos >= text.size() || !is_digit(text[pos])) return fail("no exponent digits");
        while (pos < text.size() && is_digit(text[pos])) {
            exponent = exponent * 10 + (text[pos++] - '0');
            if (exponent > decimal_detail::kMaxParsedExponent) return fail("exponent out of range");
        }
        if (exponent_negative) exponent = -exponent;
    }
    if (pos != text.size()) return fail("unexpected character");

    exponent -= static_cast<std::int64_t>(fraction.size());
    if (exponent < -decimal_detail::kMaxParsedExponent) return fail("exponent out of range");
    return {negative, decimal_detail::strip_leading_zeros(integer + fraction), exponent};
}

Decimal Decimal::from_integer(std::int64_t value) {
    const bool negative = value < 0;
    // Magnitude through unsigned arithmetic: -INT64_MIN does not fit in int64.
    auto magnitude = static_cast<std::uint64_t>(value);
    if (negative) magnitude = ~magnitude + 1;
    return {negative, std::to_string(magnitude), 0};
}

std::string Decimal::to_string() const {
    // Python's Decimal.__str__ (eng=False, capitals=1).
    const auto leftdigits = exponent_ + static_cast<std::int64_t>(digits_.size());
    const std::int64_t dotplace = (exponent_ <= 0 && leftdigits > -6) ? leftdigits : 1;
    std::string out = negative_ ? "-" : "";
    out += decimal_detail::place_point(digits_, dotplace);
    if (leftdigits != dotplace) {
        const auto e = leftdigits - dotplace;
        out += e < 0 ? "E-" : "E+";
        out += std::to_string(e < 0 ? -e : e);
    }
    return out;
}

std::string Decimal::to_plain_string() const {
    // Python's Decimal.__format__ with type "f" and no precision. A zero with a positive exponent is rescaled to
    // exponent 0 first (there is nothing to place a point in).
    const std::int64_t exponent = (is_zero() && exponent_ > 0) ? 0 : exponent_;
    const auto dotplace = exponent + static_cast<std::int64_t>(digits_.size());
    return (negative_ ? "-" : "") + decimal_detail::place_point(digits_, dotplace);
}

Decimal Decimal::normalized() const {
    if (is_zero()) return {negative_, "0", 0};
    const auto zeros = decimal_detail::trailing_zeros(digits_);
    std::string digits = digits_.substr(0, digits_.size() - zeros);
    if (digits.size() > decimal_detail::kPrecision)
        throw DecimalError("normalize: " + to_string() + " has more than 28 significant digits");
    return {negative_, std::move(digits), exponent_ + static_cast<std::int64_t>(zeros)};
}

Decimal Decimal::operator*(const Decimal& other) const {
    const bool negative = negative_ != other.negative_;
    const auto exponent = exponent_ + other.exponent_;
    std::string digits = (is_zero() || other.is_zero()) ? std::string("0") : decimal_detail::multiply_digits(digits_, other.digits_);
    if (digits.size() > decimal_detail::kPrecision)
        throw DecimalError("multiply: " + to_string() + " * " + other.to_string() + " needs more than 28 significant digits");
    Decimal result{negative, std::move(digits), exponent};
    const auto adjusted = exponent + static_cast<std::int64_t>(result.digits_.size()) - 1;
    if (adjusted > decimal_detail::kMaxExponent || exponent < -decimal_detail::kMaxExponent)
        throw DecimalError("multiply: exponent out of range");
    return result;
}

Decimal Decimal::divided_by(const Decimal& divisor) const {
    if (divisor.is_zero()) throw DecimalError("divide: division by zero");
    // The divisor must be ±10^k: a 1 followed only by zeros.
    const auto& d = divisor.digits_;
    if (d.front() != '1' || d.find_first_not_of('0', 1) != std::string::npos)
        throw DecimalError("divide: divisor " + divisor.to_string() + " is not a power of ten");
    const auto divisor_zeros = static_cast<std::int64_t>(d.size() - 1);

    const bool negative = negative_ != divisor.negative_;
    // Python computes the quotient to 29 digits, then strips trailing zeros while the exponent is below the ideal
    // exponent (dividend exponent - divisor exponent). For an exact quotient by 10^z that leaves the dividend's
    // coefficient with min(z, its trailing zeros) zeros removed.
    const auto ideal = exponent_ - divisor.exponent_;
    if (is_zero()) return {negative, "0", ideal};
    const auto removed = std::min<std::int64_t>(divisor_zeros, static_cast<std::int64_t>(decimal_detail::trailing_zeros(digits_)));
    std::string digits = digits_.substr(0, digits_.size() - static_cast<std::size_t>(removed));
    if (digits.size() > decimal_detail::kPrecision)
        throw DecimalError("divide: " + to_string() + " has more than 28 significant digits");
    const auto exponent = ideal - divisor_zeros + removed;
    const auto adjusted = exponent + static_cast<std::int64_t>(digits.size()) - 1;
    if (adjusted > decimal_detail::kMaxExponent || exponent < -decimal_detail::kMaxExponent)
        throw DecimalError("divide: exponent out of range");
    return {negative, std::move(digits), exponent};
}

bool Decimal::is_integral() const {
    if (is_zero() || exponent_ >= 0) return true;
    const auto fraction_digits = static_cast<std::size_t>(-exponent_);
    if (fraction_digits >= digits_.size()) return false;  // nonzero and below 1 in magnitude
    return digits_.find_first_not_of('0', digits_.size() - fraction_digits) == std::string::npos;
}

std::int64_t Decimal::to_integer() const {
    std::string digits = digits_;
    if (exponent_ < 0) {
        const auto fraction_digits = static_cast<std::size_t>(-exponent_);
        digits = fraction_digits >= digits.size() ? std::string("0") : digits.substr(0, digits.size() - fraction_digits);
    } else if (!is_zero()) {
        if (exponent_ > 19) throw DecimalError("int: " + to_string() + " does not fit in 64 bits");
        digits += std::string(static_cast<std::size_t>(exponent_), '0');
    }
    // Accumulate the magnitude negatively: the int64 range reaches one further below zero than above.
    std::int64_t value = 0;
    constexpr auto lowest = std::numeric_limits<std::int64_t>::min();
    for (const char c : digits) {
        const int digit = c - '0';
        if (value < (lowest + digit) / 10) throw DecimalError("int: " + to_string() + " does not fit in 64 bits");
        value = value * 10 - digit;
    }
    if (negative_) return value;
    if (value == lowest) throw DecimalError("int: " + to_string() + " does not fit in 64 bits");
    return -value;
}

int Decimal::compare(const Decimal& other) const {
    if (is_zero() && other.is_zero()) return 0;
    if (is_zero()) return other.negative_ ? 1 : -1;
    if (other.is_zero()) return negative_ ? -1 : 1;
    if (negative_ != other.negative_) return negative_ ? -1 : 1;

    // Same sign, both nonzero: compare magnitudes by adjusted exponent, then by digits aligned on the left.
    int magnitude = 0;
    const auto adjusted = exponent_ + static_cast<std::int64_t>(digits_.size());
    const auto other_adjusted = other.exponent_ + static_cast<std::int64_t>(other.digits_.size());
    if (adjusted != other_adjusted) {
        magnitude = adjusted < other_adjusted ? -1 : 1;
    } else {
        const auto width = std::max(digits_.size(), other.digits_.size());
        const std::string a = digits_ + std::string(width - digits_.size(), '0');
        const std::string b = other.digits_ + std::string(width - other.digits_.size(), '0');
        magnitude = a.compare(b) < 0 ? -1 : (a == b ? 0 : 1);
    }
    return negative_ ? -magnitude : magnitude;
}

}  // namespace vh::pricebot
