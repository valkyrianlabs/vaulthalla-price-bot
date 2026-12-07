// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/json.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace vh::pricebot::json {

namespace json_detail {

// Artifacts nest a handful of levels; anything deeper is not ours, and the bound keeps dump() and the model readers
// (both recursive) off the end of the stack.
constexpr std::size_t kMaxDepth = 64;

// Builds the document through nlohmann's SAX interface so that what its DOM parser accepts silently (a repeated key,
// a float) is refused here.
class StrictDomBuilder final : public nlohmann::json_sax<Value> {
public:
    explicit StrictDomBuilder(Value& root) : root_(root) {}

    bool null() override { return place(Value(nullptr)) != nullptr; }
    bool boolean(bool value) override { return place(Value(value)) != nullptr; }
    bool number_integer(number_integer_t value) override { return place(Value(value)) != nullptr; }
    bool number_unsigned(number_unsigned_t value) override { return place(Value(value)) != nullptr; }
    bool number_float(number_float_t /*value*/, const string_t& text) override {
        return fail("non-integer number " + text + " (rates are decimal strings, never JSON numbers)");
    }
    bool string(string_t& value) override { return place(Value(std::move(value))) != nullptr; }
    bool binary(binary_t& /*value*/) override { return fail("binary value"); }

    bool start_object(std::size_t /*elements*/) override { return open(Value::object()); }
    bool key(string_t& key) override {
        if (stack_.back()->contains(key)) return fail("duplicate object key \"" + key + "\"");
        key_ = std::move(key);
        return true;
    }
    bool end_object() override {
        stack_.pop_back();
        return true;
    }
    bool start_array(std::size_t /*elements*/) override { return open(Value::array()); }
    bool end_array() override {
        stack_.pop_back();
        return true;
    }

    bool parse_error(std::size_t /*position*/, const std::string& /*last_token*/, const Value::exception& error) override {
        return fail(error.what());
    }

    [[nodiscard]] const std::string& error() const { return error_; }

private:
    bool fail(std::string message) {
        if (error_.empty()) error_ = std::move(message);
        return false;
    }

    bool open(Value container) {
        if (stack_.size() >= kMaxDepth) return fail("nesting deeper than 64 levels");
        Value* slot = place(std::move(container));
        if (slot == nullptr) return false;
        // Safe to hold: a container's parent gains no further children until the container is closed, so the
        // parent's storage does not move while this pointer is on the stack.
        stack_.push_back(slot);
        return true;
    }

    Value* place(Value value) {
        if (stack_.empty()) {
            root_ = std::move(value);
            return &root_;
        }
        Value& parent = *stack_.back();
        if (parent.is_array()) {
            parent.push_back(std::move(value));
            return &parent.back();
        }
        Value& slot = parent[key_];
        slot = std::move(value);
        return &slot;
    }

    Value& root_;
    std::vector<Value*> stack_;
    std::string key_;
    std::string error_;
};

// Length of the valid UTF-8 sequence starting at text[i], or 0 if it is not one (overlong forms, surrogates and code
// points above U+10FFFF are invalid, as they are to orjson and to nlohmann's lexer).
std::size_t utf8_sequence_length(std::string_view text, std::size_t i) {
    const auto byte = [&](std::size_t k) { return static_cast<unsigned char>(text[k]); };
    const unsigned char lead = byte(i);
    std::size_t length = 0;
    std::uint32_t code_point = 0;
    if (lead < 0x80) return 1;
    if (lead >= 0xC2 && lead <= 0xDF) {
        length = 2;
        code_point = lead & 0x1Fu;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        length = 3;
        code_point = lead & 0x0Fu;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        length = 4;
        code_point = lead & 0x07u;
    } else {
        return 0;
    }
    if (i + length > text.size()) return 0;
    for (std::size_t k = 1; k < length; ++k) {
        const unsigned char continuation = byte(i + k);
        if ((continuation & 0xC0u) != 0x80u) return 0;
        code_point = (code_point << 6) | (continuation & 0x3Fu);
    }
    if (length == 3 && (code_point < 0x800 || (code_point >= 0xD800 && code_point <= 0xDFFF))) return 0;
    if (length == 4 && (code_point < 0x10000 || code_point > 0x10FFFF)) return 0;
    return length;
}

void dump_string(std::string& out, std::string_view text) {
    static constexpr std::array<char, 16> hex{'0', '1', '2', '3', '4', '5', '6', '7',
                                              '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    out += '"';
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c >= 0x80) {
            const std::size_t length = utf8_sequence_length(text, i);
            if (length == 0) throw JsonError("string is not valid UTF-8");
            out.append(text.substr(i, length));
            i += length;
            continue;
        }
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\f': out += "\\f"; break;
            case '\r': out += "\\r"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out += hex[c >> 4];
                    out += hex[c & 0x0Fu];
                } else {
                    out += static_cast<char>(c);
                }
        }
        ++i;
    }
    out += '"';
}

template <typename Integer>
void dump_integer(std::string& out, Integer value) {
    std::array<char, 24> buffer{};
    const auto [end, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (ec != std::errc{}) throw JsonError("integer formatting failed");
    out.append(buffer.data(), end);
}

void dump_value(std::string& out, const Value& value, std::size_t depth) {
    if (depth > kMaxDepth) throw JsonError("nesting deeper than 64 levels");
    switch (value.type()) {
        case Value::value_t::null: out += "null"; return;
        case Value::value_t::boolean: out += value.get<bool>() ? "true" : "false"; return;
        case Value::value_t::number_integer: dump_integer(out, value.get<std::int64_t>()); return;
        case Value::value_t::number_unsigned: dump_integer(out, value.get<std::uint64_t>()); return;
        case Value::value_t::string: dump_string(out, value.get_ref<const std::string&>()); return;
        case Value::value_t::array: {
            out += '[';
            bool first = true;
            for (const auto& element : value) {
                if (!first) out += ',';
                first = false;
                dump_value(out, element, depth + 1);
            }
            out += ']';
            return;
        }
        case Value::value_t::object: {
            out += '{';
            bool first = true;
            for (const auto& [key, element] : value.items()) {
                if (!first) out += ',';
                first = false;
                dump_string(out, key);
                out += ':';
                dump_value(out, element, depth + 1);
            }
            out += '}';
            return;
        }
        case Value::value_t::number_float:
            throw JsonError("non-integer number (rates are decimal strings, never JSON numbers)");
        case Value::value_t::binary:
        case Value::value_t::discarded:
            break;
    }
    throw JsonError("value has no JSON form");
}

}  // namespace json_detail

Value parse(std::string_view text) {
    Value root;
    json_detail::StrictDomBuilder builder(root);
    const bool ok = Value::sax_parse(text.begin(), text.end(), &builder, nlohmann::json::input_format_t::json,
                                     /*strict=*/true, /*ignore_comments=*/false);
    if (!ok) {
        throw JsonError("invalid JSON: " + (builder.error().empty() ? std::string("parse failed") : builder.error()));
    }
    return root;
}

std::string dump(const Value& value) {
    std::string out;
    json_detail::dump_value(out, value, 0);
    return out;
}

std::string artifact_bytes(const Value& value) {
    std::string out = dump(value);
    out += '\n';
    return out;
}

}  // namespace vh::pricebot::json
