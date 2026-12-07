// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>
#include <string_view>

// Stable JSON: the exact bytes the Python reference publishes, because artifact signatures are over those bytes.
//
// The reference writes artifacts with orjson.dumps(..., OPT_SORT_KEYS | OPT_APPEND_NEWLINE)
// (price_bot/normalizer/rating_profile.py, stable_json_bytes):
//   - object keys sorted by their UTF-8 bytes (nlohmann::json's std::map order is the same);
//   - no whitespace: "," and ":" separators;
//   - strings as raw UTF-8; only '"', '\\' and U+0000..U+001F are escaped, as \b \t \n \f \r or \u00xx (lowercase);
//     '/', DEL, U+2028/U+2029 and all other characters are written as they are;
//   - integers in decimal (int64 and uint64 range); true, false, null;
//   - artifacts end with one "\n".
// Prices are decimal strings, never JSON numbers, so no floating-point formatting is involved: a float in either
// direction is an error.
namespace vh::pricebot::json {

// Objects iterate in key byte order (std::less<> over std::string), which is orjson's OPT_SORT_KEYS order.
using Value = nlohmann::json;

class JsonError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Parses one JSON document strictly: RFC 8259 syntax, valid UTF-8, nothing after the value, no duplicate object keys
// (a document whose keys repeat reads differently in different parsers, which a signature cannot be allowed to
// cover), and no non-integer numbers. Throws JsonError.
[[nodiscard]] Value parse(std::string_view text);

// orjson.dumps(value, option=OPT_SORT_KEYS). Throws JsonError for a float, binary value or invalid UTF-8.
[[nodiscard]] std::string dump(const Value& value);

// The bytes of a published artifact: dump(value) followed by "\n" (OPT_APPEND_NEWLINE).
[[nodiscard]] std::string artifact_bytes(const Value& value);

}  // namespace vh::pricebot::json
