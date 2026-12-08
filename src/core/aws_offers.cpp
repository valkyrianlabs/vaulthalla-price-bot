// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/aws_offers.hpp"

#include "pricebot/parser.hpp"
#include "pricebot/sources.hpp"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace vh::pricebot::aws {

namespace {

constexpr std::string_view kS3 = "AmazonS3";
constexpr std::string_view kDataTransfer = "AWSDataTransfer";

// aws_offer.py SELECTORS: which SKUs each offer contributes.
struct Selector {
    std::string_view offer_code;
    std::string_view product_family;
    std::string_view usagetype;
};

constexpr std::array<Selector, 8> kSelectors{{
    {kS3, "Storage", "TimedStorage-ByteHrs"},
    {kS3, "API Request", "Requests-Tier1"},
    {kS3, "API Request", "Requests-Tier2"},
    {kS3, "Storage", "TimedStorage-SIA-ByteHrs"},
    {kS3, "API Request", "Requests-SIA-Tier1"},
    {kS3, "API Request", "Requests-SIA-Tier2"},
    {kS3, "API Request", "Retrieval-SIA"},
    {kDataTransfer, "Data Transfer", "DataTransfer-Out-Bytes"},
}};

constexpr std::array<std::string_view, 4> kMetadataKeys{"formatVersion", "offerCode", "version", "publicationDate"};

ParseError extraction_error(const std::string& message) { return {"OfferExtractionError", message}; }

// Python's type(value).__name__ for a JSON value.
std::string py_type(const json::Value& value) {
    switch (value.type()) {
        case json::Value::value_t::object: return "dict";
        case json::Value::value_t::array: return "list";
        case json::Value::value_t::string: return "str";
        case json::Value::value_t::boolean: return "bool";
        case json::Value::value_t::null: return "NoneType";
        default: return "int";
    }
}

// repr() of a JSON scalar as the reference's f"{value!r}" prints it; containers are approximated by their JSON.
std::string py_repr(const json::Value* value) {
    if (value == nullptr || value->is_null()) return "None";
    if (value->is_boolean()) return value->get<bool>() ? "True" : "False";
    if (!value->is_string()) return json::dump(*value);
    const auto& text = value->get_ref<const std::string&>();
    const char quote = text.find('\'') != std::string::npos && text.find('"') == std::string::npos ? '"' : '\'';
    std::string out(1, quote);
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == quote || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (byte < 0x20 || byte == 0x7f) {
            static constexpr char kHex[] = "0123456789abcdef";
            out += "\\x";
            out += kHex[byte >> 4];
            out += kHex[byte & 0xf];
        } else {
            out += c;
        }
    }
    out += quote;
    return out;
}

// _usagetype_matches: re.fullmatch(r"(?:[A-Z]{2,5}\d*-)?" + re.escape(base), usagetype). us-east-1 usage types are
// unprefixed; other regions carry a code such as "USE2-" or "EUC1-".
bool usagetype_matches(std::string_view usagetype, std::string_view base) {
    if (usagetype == base) return true;
    if (usagetype.size() <= base.size() || !usagetype.ends_with(base)) return false;
    std::string_view prefix = usagetype.substr(0, usagetype.size() - base.size());
    if (!prefix.ends_with('-')) return false;
    prefix.remove_suffix(1);
    std::size_t letters = 0;
    while (letters < prefix.size() && prefix[letters] >= 'A' && prefix[letters] <= 'Z') ++letters;
    if (letters < 2 || letters > 5) return false;
    for (std::size_t i = letters; i < prefix.size(); ++i)
        if (prefix[i] < '0' || prefix[i] > '9') return false;
    return true;
}

const json::Value* member(const json::Value& object, std::string_view key) {
    const auto it = object.find(std::string(key));
    return it == object.end() ? nullptr : &*it;
}

bool equals(const json::Value* value, std::string_view text) {
    return value != nullptr && value->is_string() && value->get_ref<const std::string&>() == text;
}

// SkuSelector.matches(product, region), raising where the reference would.
bool selector_matches(const Selector& selector, const json::Value& product, std::string_view region) {
    if (!product.is_object()) throw ParseError("AttributeError", "'" + py_type(product) + "' object has no attribute 'get'");
    static const json::Value kEmpty = json::Value::object();
    const json::Value* attributes = member(product, "attributes");
    if (attributes == nullptr) attributes = &kEmpty;
    if (!equals(member(product, "productFamily"), selector.product_family)) return false;
    if (!attributes->is_object())
        throw ParseError("AttributeError", "'" + py_type(*attributes) + "' object has no attribute 'get'");
    if (selector.offer_code == kDataTransfer) {
        if (!equals(member(*attributes, "fromRegionCode"), region)) return false;
        if (!equals(member(*attributes, "toLocation"), "External")) return false;
        if (!equals(member(*attributes, "transferType"), "AWS Outbound")) return false;
    } else if (!equals(member(*attributes, "regionCode"), region)) {
        return false;
    }
    const json::Value* usagetype = member(*attributes, "usagetype");
    if (usagetype == nullptr) return usagetype_matches("", selector.usagetype);
    if (!usagetype->is_string())
        throw ParseError("TypeError", "expected string or bytes-like object, got '" + py_type(*usagetype) + "'");
    return usagetype_matches(usagetype->get_ref<const std::string&>(), selector.usagetype);
}

enum class Capture { none, metadata, product, term };

struct Plan {
    bool metadata{false};
    bool products{false};
    bool terms{false};
};

// What the passes over one offer file collect.
struct Collected {
    std::map<std::string, json::Value> metadata;
    std::string offer_code;
    std::string region;
    bool products_done{false};
    bool terms_deferred{false};  // terms came before the products: read them in another pass
    std::map<std::string, json::Value> products;
    std::map<std::string, json::Value> terms;
};

// One SAX pass over an offer file, building JSON trees only where `plan` asks (see aws_offers.hpp).
class OfferScanner final : public nlohmann::json_sax<json::Value> {
public:
    OfferScanner(const Plan& plan, Collected& collected) : plan_(plan), c_(collected) {}

    bool null() override { return scalar(json::Value(nullptr)); }
    bool boolean(bool value) override { return scalar(json::Value(value)); }
    bool number_integer(number_integer_t value) override { return scalar(json::Value(value)); }
    bool number_unsigned(number_unsigned_t value) override { return scalar(json::Value(value)); }
    bool number_float(number_float_t /*value*/, const string_t& text) override {
        if (capturing_ || position() != Capture::none)
            return fail(extraction_error("AWS offer has a non-integer number " + text + " where prices are decimal strings"));
        return structure_scalar(json::Value(0));
    }
    bool string(string_t& value) override { return scalar(json::Value(std::move(value))); }
    bool binary(binary_t& /*value*/) override { return fail(ParseError("JSONDecodeError", "binary value")); }

    bool start_object(std::size_t /*elements*/) override { return open(true); }
    bool start_array(std::size_t /*elements*/) override { return open(false); }
    bool end_object() override { return close(); }
    bool end_array() override { return close(); }
    bool key(string_t& key) override {
        if (capturing_) {
            capture_key_ = std::move(key);
            return true;
        }
        frames_.back().key = std::move(key);
        return true;
    }

    bool parse_error(std::size_t /*position*/, const std::string& /*last_token*/,
                     const json::Value::exception& error) override {
        return fail(ParseError("JSONDecodeError", error.what()));
    }

    [[nodiscard]] const std::optional<ParseError>& error() const { return error_; }

private:
    struct Frame {
        bool object;
        std::string key;
    };

    bool fail(ParseError error) {
        if (!error_) error_ = std::move(error);
        return false;
    }

    // Where a value starting now sits, and whether the plan wants it.
    [[nodiscard]] Capture position() const {
        for (const Frame& frame : frames_)
            if (!frame.object) return Capture::none;
        if (frames_.size() == 1) {
            if (!plan_.metadata) return Capture::none;
            for (const auto key : kMetadataKeys)
                if (frames_[0].key == key) return Capture::metadata;
            return Capture::none;
        }
        if (frames_.size() == 2 && plan_.products && frames_[0].key == "products") return Capture::product;
        if (frames_.size() == 3 && plan_.terms && frames_[0].key == "terms" && frames_[1].key == "OnDemand" &&
            c_.products_done && c_.products.contains(frames_[2].key))
            return Capture::term;
        return Capture::none;
    }

    // A value outside what is captured: the reference's shape checks on the containers it walks.
    bool structure_scalar(const json::Value& value) {
        if (frames_.empty()) return fail(ParseError("AttributeError", "'" + py_type(value) + "' object has no attribute 'get'"));
        if (frames_.size() == 1 && frames_[0].object && plan_.products && frames_[0].key == "products")
            return fail(ParseError("AttributeError", "'" + py_type(value) + "' object has no attribute 'items'"));
        if (frames_.size() == 1 && frames_[0].object && plan_.terms && frames_[0].key == "terms")
            return fail(ParseError("AttributeError", "'" + py_type(value) + "' object has no attribute 'get'"));
        return true;
    }

    bool scalar(json::Value value) {
        if (capturing_) return place(std::move(value));
        const Capture capture = position();
        if (capture == Capture::none) return structure_scalar(value);
        begin_capture(capture);
        captured_ = std::move(value);
        return deliver();
    }

    bool open(bool object) {
        if (capturing_) {
            if (!count()) return false;
            json::Value container = object ? json::Value::object() : json::Value::array();
            json::Value* slot = place_slot(std::move(container));
            stack_.push_back(slot);
            return true;
        }
        const Capture capture = position();
        if (capture != Capture::none) {
            begin_capture(capture);
            captured_ = object ? json::Value::object() : json::Value::array();
            ++values_;
            stack_.push_back(&captured_);
            return true;
        }
        if (frames_.empty() && !object) return fail(ParseError("AttributeError", "'list' object has no attribute 'get'"));
        if (frames_.size() == 1 && frames_[0].object) {
            const std::string& key = frames_[0].key;
            if (plan_.products && key == "products") {
                if (!object) return fail(ParseError("AttributeError", "'list' object has no attribute 'items'"));
                c_.products.clear();  // a repeated key: the last one wins, as json.load reads it
                c_.products_done = false;
            }
            if (plan_.terms && key == "terms") {
                if (!object) return fail(ParseError("AttributeError", "'list' object has no attribute 'get'"));
                c_.terms.clear();
            }
        }
        if (frames_.size() == 2 && frames_[0].object && frames_[1].object && plan_.terms && frames_[0].key == "terms" &&
            frames_[1].key == "OnDemand") {
            c_.terms.clear();
            if (!c_.products_done) c_.terms_deferred = true;
        }
        frames_.push_back({object, {}});
        return true;
    }

    bool close() {
        if (capturing_) {
            stack_.pop_back();
            return stack_.empty() ? deliver() : true;
        }
        frames_.pop_back();
        if (frames_.size() == 1 && frames_[0].object && plan_.products && frames_[0].key == "products")
            c_.products_done = true;
        return true;
    }

    void begin_capture(Capture capture) {
        capturing_ = true;
        kind_ = capture;
        values_ = 0;
        stack_.clear();
        captured_ = json::Value();
    }

    bool count() {
        if (++values_ <= kMaxCapturedValues) return true;
        const std::string what = kind_ == Capture::product ? "product " + frames_.back().key
                                 : kind_ == Capture::term  ? "OnDemand term of " + frames_.back().key
                                                           : "field " + frames_.back().key;
        return fail(extraction_error("AWS offer " + what + " holds more than " + std::to_string(kMaxCapturedValues) +
                                     " JSON values; not a Price List entry"));
    }

    json::Value* place_slot(json::Value value) {
        json::Value& parent = *stack_.back();
        if (parent.is_array()) {
            parent.push_back(std::move(value));
            return &parent.back();
        }
        json::Value& slot = parent[capture_key_];
        slot = std::move(value);  // a repeated key: the last one wins, as json.load reads it
        return &slot;
    }

    bool place(json::Value value) {
        if (!count()) return false;
        place_slot(std::move(value));
        return true;
    }

    bool deliver() {
        capturing_ = false;
        const std::string& key = frames_.back().key;
        try {
            switch (kind_) {
                case Capture::metadata: c_.metadata[key] = std::move(captured_); break;
                case Capture::product: {
                    bool keep = false;
                    for (const Selector& selector : kSelectors) {
                        if (selector.offer_code != c_.offer_code) continue;
                        if (selector_matches(selector, captured_, c_.region)) {
                            keep = true;
                            break;
                        }
                    }
                    if (keep) {
                        c_.products[key] = std::move(captured_);
                        if (c_.products.size() > kMaxKeptSkus)
                            return fail(extraction_error("AWS offer " + c_.offer_code + " keeps more than " +
                                                         std::to_string(kMaxKeptSkus) + " SKUs for " + c_.region));
                    } else {
                        c_.products.erase(key);
                    }
                    break;
                }
                case Capture::term: c_.terms[key] = std::move(captured_); break;
                case Capture::none: break;
            }
        } catch (const ParseError& error) {
            return fail(error);
        }
        captured_ = json::Value();
        return true;
    }

    const Plan& plan_;
    Collected& c_;
    std::vector<Frame> frames_;
    bool capturing_{false};
    Capture kind_{Capture::none};
    json::Value captured_;
    std::vector<json::Value*> stack_;
    std::string capture_key_;
    std::size_t values_{0};
    std::optional<ParseError> error_;
};

void scan(std::istream& in, const Plan& plan, Collected& collected) {
    in.clear();
    in.seekg(0);
    if (!in) throw ParseError("OSError", "cannot rewind the AWS offer file");
    OfferScanner scanner(plan, collected);
    const bool ok = json::Value::sax_parse(in, &scanner);
    if (!ok) {
        if (scanner.error()) throw *scanner.error();
        throw ParseError("JSONDecodeError", "AWS offer is not valid JSON");
    }
}

json::Value meta_or_null(const Collected& c, std::string_view key) {
    const auto it = c.metadata.find(std::string(key));
    return it == c.metadata.end() ? json::Value(nullptr) : it->second;
}

// A temporary file under `directory`, removed when this goes out of scope.
class TemporaryFile {
public:
    explicit TemporaryFile(const std::filesystem::path& directory) {
        std::string pattern = (directory / ".aws-offer-XXXXXX").string();
        fd_ = ::mkstemp(pattern.data());
        if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "cannot create a temporary file in " + directory.string());
        path_ = pattern;
    }
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;
    ~TemporaryFile() {
        if (fd_ >= 0) ::close(fd_);
        ::unlink(path_.c_str());
    }

    void reset() {
        if (::ftruncate(fd_, 0) != 0 || ::lseek(fd_, 0, SEEK_SET) != 0)
            throw std::system_error(errno, std::generic_category(), "cannot truncate " + path_.string());
    }

    bool write(std::string_view chunk) {
        while (!chunk.empty()) {
            const ssize_t n = ::write(fd_, chunk.data(), chunk.size());
            if (n < 0) {
                if (errno == EINTR) continue;
                error_ = errno;
                return false;
            }
            chunk.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    }

    [[nodiscard]] int write_error() const { return error_; }
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    int fd_{-1};
    int error_{0};
    std::filesystem::path path_;
};

json::Value download_and_trim(Transport& transport, const Clock& clock, const std::filesystem::path& scratch_dir,
                              std::string_view code, std::string_view region) {
    const std::string url = sources::aws_offer_url(code, region);
    TemporaryFile file(scratch_dir);
    auto result = sources::fetch_with_retries(
        transport, clock, url, sources::kAwsOfferLimits, [&] { file.reset(); },
        [&](std::string_view chunk) { return file.write(chunk); });
    if (!result) {
        if (result.error().kind == FetchFailure::Kind::aborted && file.write_error() != 0)
            throw std::system_error(file.write_error(), std::generic_category(), "cannot write " + file.path().string());
        throw sources::FetchError(std::move(result.error()));
    }
    std::ifstream in(file.path(), std::ios::binary);
    if (!in) throw std::system_error(errno, std::generic_category(), "cannot read " + file.path().string());
    return trim_offer(in, region, url);
}

}  // namespace

json::Value trim_offer(std::istream& in, std::string_view region, std::string_view url) {
    Collected c;
    c.region = std::string(region);
    scan(in, Plan{.metadata = true}, c);
    const json::Value code = meta_or_null(c, "offerCode");
    if (!code.is_string() || (code.get_ref<const std::string&>() != kS3 && code.get_ref<const std::string&>() != kDataTransfer))
        throw extraction_error("unexpected AWS offerCode " + py_repr(&code));
    c.offer_code = code.get<std::string>();

    scan(in, Plan{.products = true, .terms = true}, c);
    c.products_done = true;
    if (c.terms_deferred) {
        c.terms_deferred = false;
        scan(in, Plan{.terms = true}, c);
    }

    json::Value products = json::Value::object();
    json::Value on_demand = json::Value::object();
    for (auto& [sku, product] : c.products) {
        products[sku] = std::move(product);
        if (const auto term = c.terms.find(sku); term != c.terms.end()) on_demand[sku] = std::move(term->second);
    }
    json::Value trimmed = {
        {"formatVersion", meta_or_null(c, "formatVersion")},
        {"offerCode", c.offer_code},
        {"version", meta_or_null(c, "version")},
        {"publicationDate", meta_or_null(c, "publicationDate")},
        {"products", std::move(products)},
        {"terms", {{"OnDemand", std::move(on_demand)}}},
    };
    if (!url.empty()) trimmed["url"] = std::string(url);
    return trimmed;
}

std::string snapshot_bytes(const json::Value& regions) {
    return json::artifact_bytes({{"format", kExtractFormat}, {"regions", regions}});
}

std::string fetch_bundle(Transport& transport, const Clock& clock, const std::filesystem::path& scratch_dir,
                         std::string_view retrieved_at, const RegionValidator& validate) {
    json::Value regions = json::Value::object();
    for (const auto region : sources::kAwsRegions) {
        json::Value offers = json::Value::object();
        for (const auto code : sources::kAwsOfferCodes)
            offers[std::string(code)] = download_and_trim(transport, clock, scratch_dir, code, region);
        if (validate) validate(region, snapshot_bytes({{std::string(region), offers}}));
        regions[std::string(region)] = std::move(offers);
    }
    return json::artifact_bytes({{"format", kExtractFormat}, {"retrieved_at", retrieved_at}, {"regions", std::move(regions)}});
}

}  // namespace vh::pricebot::aws
