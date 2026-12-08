// Copyright (c) 2026 Valkyrian Labs LLC
//
// AWS S3: price_bot/providers/aws_s3.py (profiles) and price_bot/providers/aws_offer.py (extract_region_prices,
// parse_payload). The payload is the stored snapshot: per region, the AmazonS3 and AWSDataTransfer offers of the AWS
// Price List Bulk API, trimmed to the SKUs Vaulthalla prices. Extraction refuses missing, ambiguous or drifted SKUs, so
// a format change fails the refresh instead of publishing wrong numbers.
//
// The snapshot is untrusted JSON: every access the reference makes is checked here, and where the reference's Python
// would raise (a KeyError, an AttributeError on a value of the wrong type, ...) this raises a ParseError of the same
// type and message. Known divergences, all on input the reference never stores: the JSON reader refuses what Python's
// json accepts loosely (non-integer numbers, NaN, duplicate keys, nesting beyond 64 levels; type "JSONDecodeError"
// with this reader's message), Decimal strings with whitespace, underscores, NaN or Infinity are refused
// (InvalidOperation) where Python reads them, and objects are walked in key order, which is the document order of the
// sorted-key snapshot the reference writes.
#include "common.hpp"
#include "pricebot/json.hpp"
#include "pricebot/parse/providers.hpp"
#include "pricebot/parse/regex.hpp"
#include "pricebot/parse/text.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vh::pricebot::parse {

namespace {

using json::Value;
using providers::dec;

constexpr std::string_view kS3Offer = "AmazonS3";
constexpr std::string_view kDataTransferOffer = "AWSDataTransfer";
constexpr std::string_view kExtractFormat = "vaulthalla.aws-s3-offer-extract.v1";
constexpr std::string_view kPricingPageUrl = "https://aws.amazon.com/s3/pricing/";
constexpr std::string_view kStorageClassDocUrl = "https://docs.aws.amazon.com/AmazonS3/latest/userguide/storage-class-intro.html";

// STORAGE_CLASSES
constexpr std::array<std::string_view, 2> kStorageClasses{"standard", "standard-ia"};

// SELECTORS: which SKU of which offer gives each price. An empty storage class is the reference's None ("shared").
struct Selector {
    std::string_view key;
    std::string_view offer_code;
    std::string_view product_family;
    std::string_view usagetype;
    std::string_view unit;
    std::string_view storage_class;
};

constexpr std::array<Selector, 8> kSelectors{{
    {"storage", kS3Offer, "Storage", "TimedStorage-ByteHrs", "GB-Mo", "standard"},
    {"request_tier1", kS3Offer, "API Request", "Requests-Tier1", "Requests", "standard"},
    {"request_tier2", kS3Offer, "API Request", "Requests-Tier2", "Requests", "standard"},
    {"storage", kS3Offer, "Storage", "TimedStorage-SIA-ByteHrs", "GB-Mo", "standard-ia"},
    {"request_tier1", kS3Offer, "API Request", "Requests-SIA-Tier1", "Requests", "standard-ia"},
    {"request_tier2", kS3Offer, "API Request", "Requests-SIA-Tier2", "Requests", "standard-ia"},
    {"retrieval", kS3Offer, "API Request", "Retrieval-SIA", "GB", "standard-ia"},
    {"egress", kDataTransferOffer, "Data Transfer", "DataTransfer-Out-Bytes", "GB", ""},
}};

// DOCUMENTED_MINIMUMS: constants the Price List does not carry.
struct Minimums {
    std::int64_t days;
    std::int64_t bytes;
};

Minimums documented_minimums(std::string_view storage_class) {
    return storage_class == "standard-ia" ? Minimums{30, 131072} : Minimums{0, 0};
}

std::string offer_url(std::string_view offer_code, std::string_view region) {
    return "https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/" + std::string(offer_code) + "/current/" +
           std::string(region) + "/index.json";
}

// ── What Python does with a JSON value of unexpected type ──────────────────────────────────────────────────────────

ParseError extraction_error(const std::string& message) { return {"OfferExtractionError", message}; }

std::string type_name(const Value& value) {
    switch (value.type()) {
        case Value::value_t::null: return "NoneType";
        case Value::value_t::boolean: return "bool";
        case Value::value_t::number_integer:
        case Value::value_t::number_unsigned: return "int";
        case Value::value_t::number_float: return "float";
        case Value::value_t::string: return "str";
        case Value::value_t::array: return "list";
        case Value::value_t::object: return "dict";
        default: return "object";
    }
}

[[noreturn]] void attribute_error(const Value& value, std::string_view attribute) {
    throw ParseError("AttributeError", "'" + type_name(value) + "' object has no attribute '" + std::string(attribute) + "'");
}

// repr(value) of the JSON value json.loads would have made.
std::string py_repr(const Value& value) {
    switch (value.type()) {
        case Value::value_t::null: return "None";
        case Value::value_t::boolean: return value.get<bool>() ? "True" : "False";
        case Value::value_t::number_integer:
        case Value::value_t::number_unsigned: return json::dump(value);
        case Value::value_t::string: return text::repr(value.get_ref<const std::string&>());
        case Value::value_t::array: {
            std::string out = "[";
            for (std::size_t i = 0; i < value.size(); ++i) out += (i ? ", " : "") + py_repr(value[i]);
            return out + "]";
        }
        case Value::value_t::object: {
            std::string out = "{";
            bool first = true;
            for (const auto& [key, item] : value.items()) {
                out += (first ? "" : ", ") + text::repr(key) + ": " + py_repr(item);
                first = false;
            }
            return out + "}";
        }
        default: return "<" + type_name(value) + ">";
    }
}

// str(value)
std::string py_str(const Value& value) { return value.is_string() ? value.get<std::string>() : py_repr(value); }

const Value& none() {
    static const Value null_value(nullptr);
    return null_value;
}

const Value& empty_dict() {
    static const Value empty = Value::object();
    return empty;
}

// obj.get(key, fallback)
const Value& get(const Value& object, std::string_view key, const Value& fallback = none()) {
    if (!object.is_object()) attribute_error(object, "get");
    const auto it = object.find(std::string(key));
    return it == object.end() ? fallback : *it;
}

// obj[key] with a str key
const Value& subscript(const Value& object, std::string_view key) {
    switch (object.type()) {
        case Value::value_t::object: {
            const auto it = object.find(std::string(key));
            if (it == object.end()) throw ParseError("KeyError", text::repr(key));
            return *it;
        }
        case Value::value_t::array: throw ParseError("TypeError", "list indices must be integers or slices, not str");
        case Value::value_t::string: throw ParseError("TypeError", "string indices must be integers, not 'str'");
        default: throw ParseError("TypeError", "'" + type_name(object) + "' object is not subscriptable");
    }
}

// bool(value)
bool truthy(const Value& value) {
    switch (value.type()) {
        case Value::value_t::null: return false;
        case Value::value_t::boolean: return value.get<bool>();
        case Value::value_t::number_integer:
        case Value::value_t::number_unsigned: return json::dump(value) != "0";
        case Value::value_t::string: return !value.get_ref<const std::string&>().empty();
        default: return !value.empty();
    }
}

// len(value)
std::size_t py_len(const Value& value) {
    if (value.is_string()) {
        std::size_t code_points = 0;
        for (const char c : value.get_ref<const std::string&>())
            if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++code_points;
        return code_points;
    }
    if (value.is_array() || value.is_object()) return value.size();
    throw ParseError("TypeError", "object of type '" + type_name(value) + "' has no len()");
}

// Decimal(value)
Decimal to_decimal(const Value& value) {
    switch (value.type()) {
        case Value::value_t::string:
            try {
                return Decimal::parse(value.get_ref<const std::string&>());
            } catch (const DecimalError&) {
                throw ParseError("InvalidOperation", "[<class 'decimal.ConversionSyntax'>]");
            }
        case Value::value_t::number_integer:
        case Value::value_t::number_unsigned: return Decimal::parse(json::dump(value));
        case Value::value_t::boolean: return Decimal::from_integer(value.get<bool>() ? 1 : 0);
        case Value::value_t::array:
            // Decimal(list) reads a (sign, digits, exponent) tuple; no offer carries one.
            throw ParseError("ValueError", "argument must be a sequence of length 3");
        default: throw ParseError("TypeError", "conversion from " + type_name(value) + " to Decimal is not supported");
    }
}

bool is_str(const Value& value, std::string_view expected) {
    return value.is_string() && value.get_ref<const std::string&>() == expected;
}

// _plain(): format(value.normalize(), "f")
std::string plain(const Decimal& value) { return value.normalized().to_plain_string(); }

// ── Extraction (aws_offer.py) ──────────────────────────────────────────────────────────────────────────────────────

struct RateBand {
    std::string start;
    std::optional<std::string> end;
    std::string rate;
};

struct ClassPrices {
    std::vector<RateBand> storage_gb_month;
    std::string request_tier1_per_1000;
    std::string request_tier2_per_1000;
    std::optional<std::string> retrieval_gb;
};

struct RegionPrices {
    std::string region;
    std::map<std::string, ClassPrices> classes;
    std::vector<RateBand> egress_gb;
    Value offers = Value::object();
    std::map<std::string, std::map<std::string, std::string>> skus;
};

// _usagetype_matches(): us-east-1 usage types are unprefixed, other regions carry one short code ("USE2-", "EUC1-").
class UsagetypeMatcher {
public:
    explicit UsagetypeMatcher(std::string_view base) : regex_(R"(\A(?:[A-Z]{2,5}\d*-)?)" + escape(base) + R"(\Z)") {}

    [[nodiscard]] bool matches(const Value& usagetype) const {
        if (!usagetype.is_string()) {
            throw ParseError("TypeError", "expected string or bytes-like object, got '" + type_name(usagetype) + "'");
        }
        return regex_.search(usagetype.get_ref<const std::string&>()).has_value();
    }

private:
    static std::string escape(std::string_view text) {
        std::string out;
        for (const char c : text) {
            const bool word = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
            if (!word) out += '\\';
            out += c;
        }
        return out;
    }

    Regex regex_;
};

// One matcher per selector, compiled once (a Regex is safe to share between threads).
const UsagetypeMatcher& usagetype_matcher(std::size_t selector_index) {
    static const std::array<UsagetypeMatcher, kSelectors.size()> matchers = [] {
        return [&]<std::size_t... I>(std::index_sequence<I...>) {
            return std::array<UsagetypeMatcher, kSelectors.size()>{UsagetypeMatcher(kSelectors[I].usagetype)...};
        }(std::make_index_sequence<kSelectors.size()>{});
    }();
    return matchers.at(selector_index);
}

// SkuSelector.matches(product, region)
bool selector_matches(const Selector& selector, const UsagetypeMatcher& usagetype, const Value& product, std::string_view region) {
    const Value& attributes = get(product, "attributes", empty_dict());
    if (!is_str(get(product, "productFamily"), selector.product_family)) return false;
    if (selector.offer_code == kDataTransferOffer) {
        if (!is_str(get(attributes, "fromRegionCode"), region)) return false;
        if (!is_str(get(attributes, "toLocation"), "External")) return false;
        if (!is_str(get(attributes, "transferType"), "AWS Outbound")) return false;
    } else if (!is_str(get(attributes, "regionCode"), region)) {
        return false;
    }
    static const Value empty_string = "";
    return usagetype.matches(get(attributes, "usagetype", empty_string));
}

// _rate_bands(offer, sku, unit=..., label=...)
std::vector<RateBand> rate_bands(const Value& offer, const std::string& sku, std::string_view unit, const std::string& label) {
    const Value& terms = get(get(get(offer, "terms", empty_dict()), "OnDemand", empty_dict()), sku);
    if (!truthy(terms) || py_len(terms) != 1) throw extraction_error("expected exactly one OnDemand term for " + label);
    if (!terms.is_object()) attribute_error(terms, "values");
    const Value& price_dimensions = get(terms.begin().value(), "priceDimensions", empty_dict());
    if (!price_dimensions.is_object()) attribute_error(price_dimensions, "values");

    // sorted(..., key=lambda item: Decimal(item["beginRange"])): every key first, then a stable sort.
    std::vector<std::pair<Decimal, const Value*>> dimensions;
    for (const Value& item : price_dimensions) dimensions.emplace_back(to_decimal(subscript(item, "beginRange")), &item);
    std::stable_sort(dimensions.begin(), dimensions.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    if (dimensions.empty()) throw extraction_error("no price dimensions for " + label);

    std::vector<RateBand> bands;
    Decimal expected_start = dec("0");
    for (const auto& [start, dimension_ptr] : dimensions) {
        const Value& dimension = *dimension_ptr;
        const Value& dimension_unit = get(dimension, "unit");
        if (!is_str(dimension_unit, unit)) {
            throw extraction_error("unexpected unit " + py_repr(dimension_unit) + " for " + label + "; expected " + text::repr(unit));
        }
        const Value& usd = get(get(dimension, "pricePerUnit", empty_dict()), "USD");
        if (usd.is_null()) throw extraction_error("no USD price for " + label);
        if (start != expected_start) throw extraction_error("non-contiguous tiers for " + label);
        const Value& end_raw = get(dimension, "endRange");
        std::optional<Decimal> end;
        if (!end_raw.is_null() && !is_str(end_raw, "Inf")) end = to_decimal(end_raw);
        RateBand band;
        band.start = plain(start);
        if (end) band.end = plain(*end);
        band.rate = plain(to_decimal(usd));
        bands.push_back(std::move(band));
        if (!end) break;
        expected_start = *end;
    }
    if (bands.back().end) throw extraction_error("open-ended final tier missing for " + label);
    return bands;
}

// extract_region_prices(s3_offer, data_transfer_offer, region)
RegionPrices extract_region_prices(const Value& s3_offer, const Value& data_transfer_offer, const std::string& region) {
    const std::array<std::pair<std::string_view, const Value*>, 2> offers{{{kS3Offer, &s3_offer}, {kDataTransferOffer, &data_transfer_offer}}};
    for (const auto& [code, offer] : offers) {
        const Value& offer_code = get(*offer, "offerCode");
        if (!is_str(offer_code, code)) {
            throw extraction_error("expected offerCode " + std::string(code) + ", got " + py_repr(offer_code));
        }
    }

    std::map<std::pair<std::string, std::string>, std::vector<RateBand>> values;
    RegionPrices out;
    out.region = region;
    for (std::size_t index = 0; index < kSelectors.size(); ++index) {
        const Selector& selector = kSelectors[index];
        const Value& offer = selector.offer_code == kS3Offer ? s3_offer : data_transfer_offer;
        const Value& products = get(offer, "products", empty_dict());
        if (!products.is_object()) attribute_error(products, "items");
        const UsagetypeMatcher& usagetype = usagetype_matcher(index);
        std::vector<std::string> hits;
        for (const auto& [sku, product] : products.items())
            if (selector_matches(selector, usagetype, product, region)) hits.push_back(sku);
        const std::string label = region + " " + std::string(selector.offer_code) + " " + std::string(selector.usagetype);
        if (hits.size() != 1) {
            throw extraction_error("expected exactly one SKU for " + label + ", found " + std::to_string(hits.size()));
        }
        values[{std::string(selector.storage_class), std::string(selector.key)}] = rate_bands(offer, hits.front(), selector.unit, label);
        out.skus[selector.storage_class.empty() ? "shared" : std::string(selector.storage_class)][std::string(selector.key)] = hits.front();
    }

    const auto single = [&](const std::string& storage_class, const std::string& key) {
        const std::vector<RateBand>& bands = values.at({storage_class, key});
        if (bands.size() != 1) {
            throw extraction_error("expected a flat rate for " + region + " " + storage_class + " " + key + ", found " +
                                   std::to_string(bands.size()) + " tiers");
        }
        return dec(bands.front().rate);
    };
    const Decimal thousand = dec("1000");
    for (const std::string_view name : kStorageClasses) {
        const std::string storage_class(name);
        const bool has_retrieval = values.contains({storage_class, "retrieval"});
        ClassPrices prices;
        prices.storage_gb_month = values.at({storage_class, "storage"});
        // The Price List quotes requests per single request; profiles use per-1,000.
        prices.request_tier1_per_1000 = plain(single(storage_class, "request_tier1") * thousand);
        prices.request_tier2_per_1000 = plain(single(storage_class, "request_tier2") * thousand);
        if (has_retrieval) prices.retrieval_gb = plain(single(storage_class, "retrieval"));
        out.classes[storage_class] = std::move(prices);
    }
    out.egress_gb = values.at({"", "egress"});
    for (const auto& [code, offer] : offers) {
        const Value& url = get(*offer, "url");
        out.offers[std::string(code)] = {
            {"version", py_str(get(*offer, "version"))},
            {"publication_date", py_str(get(*offer, "publicationDate"))},
            {"url", truthy(url) ? py_str(url) : offer_url(code, region)},
        };
    }
    return out;
}

// parse_payload(payload)
std::vector<RegionPrices> parse_snapshot(std::string_view payload) {
    Value data;
    try {
        data = json::parse(payload);
    } catch (const json::JsonError& error) {
        throw ParseError("JSONDecodeError", error.what());
    }
    const Value& payload_format = get(data, "format");
    if (!is_str(payload_format, kExtractFormat)) {
        throw extraction_error("unsupported AWS S3 snapshot format " + py_repr(payload_format));
    }
    const Value& regions = subscript(data, "regions");
    if (!regions.is_object()) attribute_error(regions, "items");
    std::vector<RegionPrices> out;
    for (const auto& [region, offers] : regions.items()) {
        const Value& s3_offer = subscript(offers, kS3Offer);
        const Value& data_transfer_offer = subscript(offers, kDataTransferOffer);
        out.push_back(extract_region_prices(s3_offer, data_transfer_offer, region));
    }
    if (out.empty()) throw extraction_error("AWS S3 snapshot contains no regions");
    return out;
}

// ── Profiles (aws_s3.py) ───────────────────────────────────────────────────────────────────────────────────────────

const std::vector<std::string>& versioning_doc_urls() {
    static const std::vector<std::string> urls{
        "https://docs.aws.amazon.com/AmazonS3/latest/userguide/Versioning.html",
        "https://docs.aws.amazon.com/AmazonS3/latest/userguide/DeleteMarker.html",
        "https://docs.aws.amazon.com/AmazonS3/latest/userguide/lifecycle-expire-general-considerations.html",
        std::string(kStorageClassDocUrl),
        std::string(kPricingPageUrl),
    };
    return urls;
}

const std::vector<std::string>& versioning_notes() {
    static const std::vector<std::string> notes{
        "Noncurrent versions are billed at the storage rate of their storage class.",
        "Each version is a full copy of the object, not a diff: three stored versions bill as three objects.",
        "Delete markers are billed as storage equal to the UTF-8 byte length of their key name.",
        "DELETE requests are free, including deletes of a specific version.",
        "Lifecycle expiration (including NoncurrentVersionExpiration) is not charged as a request, "
        "and expired objects stop accruing storage.",
        "Once enabled, versioning can only be suspended, never disabled; existing versions keep "
        "billing while suspended.",
        "LIST requests (including ListObjectVersions) are billed at the S3 Standard "
        "PUT/COPY/POST/LIST rate regardless of storage class.",
    };
    return notes;
}

// VERSIONING_OPERATIONS: additive operation keys only, so daemons that predate versioning support are unaffected.
constexpr std::array<std::pair<std::string_view, std::string_view>, 7> kVersioningOperations{{
    {"ListObjectVersions", "request_write"},
    {"GetObjectVersion", "request_read"},
    {"HeadObjectVersion", "request_read"},
    {"CopyObjectVersion", "request_write"},
    {"PutBucketVersioning", "request_write"},
    {"GetBucketVersioning", "request_read"},
    {"DeleteObjectVersion", "free_operations"},
}};

constexpr std::array<std::pair<std::string_view, std::string_view>, 13> kOperations{{
    {"ListObjectsV2", "request_write"},
    {"HeadObject", "request_read"},
    {"GetObject", "request_read"},
    {"PutObject", "request_write"},
    {"CopyObject", "request_write"},
    {"CreateMultipartUpload", "request_write"},
    {"UploadPart", "request_write"},
    {"UploadPartCopy", "request_write"},
    {"CompleteMultipartUpload", "request_write"},
    {"AbortMultipartUpload", "free_operations"},
    {"DeleteObject", "free_operations"},
    // This class's Tier1 rate is AWS's lifecycle transition rate into the class (transitions into S3 Standard do not
    // exist), so the mapping is left as is.
    {"LifecycleTransition", "request_write"},
    {"RestoreObject", "request_write"},
}};

// aws_versioning(storage_class)
VersioningCapability aws_versioning(std::string_view storage_class) {
    const Minimums minimums = documented_minimums(storage_class);
    VersioningCapability out;
    out.supported = true;
    out.status = VersioningStatus::supported;
    out.noncurrent_storage_billing = "storage_class_rate";
    out.delete_marker_billing = "key_name_bytes";
    out.noncurrent_expiration_lifecycle = true;
    out.lifecycle_expiration_request_charge = false;
    out.minimum_storage_duration_days = minimums.days;
    out.minimum_billable_object_size_bytes = minimums.bytes;
    out.irreversible_enable = true;
    out.documentation_urls = versioning_doc_urls();
    out.notes = versioning_notes();
    if (minimums.days != 0) {
        out.notes.push_back("Noncurrent versions in this class are subject to the " + std::to_string(minimums.days) +
                            "-day minimum storage duration and the " + std::to_string(minimums.bytes) +
                            "-byte minimum billable object size; expiring or deleting a version early bills the remaining days.");
        out.notes.push_back(
            "This profile maps ListObjectVersions and ListObjectsV2 to this class's PUT/COPY/POST/LIST rate, which "
            "over-estimates LIST cost (AWS bills LIST at the S3 Standard rate).");
    }
    return out;
}

// _tiers(bands, rate_unit)
std::vector<RateTier> tiers(const std::vector<RateBand>& bands, const std::string& rate_unit) {
    std::vector<RateTier> out;
    for (const RateBand& band : bands) {
        out.push_back(RateTier{dec(band.start), band.end ? std::optional<Decimal>(dec(*band.end)) : std::nullopt, dec(band.rate), rate_unit});
    }
    return out;
}

// AwsS3Fetcher._profile(region_prices, storage_class, ...)
RatingProfile aws_profile(const RegionPrices& region_prices, const std::string& storage_class, const ParseInputs& inputs) {
    const ClassPrices& prices = region_prices.classes.at(storage_class);
    const Minimums minimums = documented_minimums(storage_class);

    JsonObject provenance = {
        {"source", "AWS Price List Bulk API per-region offer files (AmazonS3 + AWSDataTransfer)"},
        {"pricing_page", kPricingPageUrl},
        {"offers", region_prices.offers},
        {"documented_constants",
         {{"minimum_storage_duration_days", minimums.days},
          {"minimum_billable_object_size_bytes", minimums.bytes},
          {"documentation_url", kStorageClassDocUrl}}},
        {"notes",
         {"Request rates are converted from the Price List's per-request USD to per-1,000.",
          "Storage and egress carry the Price List volume tiers; estimators use the first tier.",
          "The AWS 100 GB/month account-wide data transfer free tier is not modeled."}},
    };
    if (!region_prices.skus.empty()) {
        Value skus = Value::object();
        if (const auto it = region_prices.skus.find(storage_class); it != region_prices.skus.end())
            for (const auto& [key, sku] : it->second) skus[key] = sku;
        if (const auto it = region_prices.skus.find("shared"); it != region_prices.skus.end())
            for (const auto& [key, sku] : it->second) skus[key] = sku;
        provenance["skus"] = std::move(skus);
    }

    build::BaseProfile spec;
    spec.provider_id = "aws-s3";
    spec.display_name = "AWS S3";
    spec.region = region_prices.region;
    spec.storage_class = storage_class;
    spec.confidence_level = "high";
    spec.confidence_score = "0.93";
    spec.confidence_reasons = {"prices extracted from official AWS Price List Bulk API offer files",
                               "minimum storage duration and object size are documented constants"};
    spec.provenance = std::move(provenance);
    spec.versioning = aws_versioning(storage_class);
    RatingProfile profile = build::base_profile(spec, inputs.generated_at, inputs.catalog_version, inputs.source_snapshot_sha256);

    Meter storage = build::meter(providers::billed("storage", "storage_byte_hours", "byte_hour",
                                                   dec(prices.storage_gb_month.front().rate), "gb_month"));
    storage.tiers = tiers(prices.storage_gb_month, "gb_month");
    Meter egress = build::meter(providers::billed("egress", "egress_bytes", "byte", dec(region_prices.egress_gb.front().rate), "gb"));
    egress.tiers = tiers(region_prices.egress_gb, "gb");
    profile.meters = {
        {"storage", std::move(storage)},
        {"request_write", build::meter(providers::billed("request_write", "request", "operation",
                                                         dec(prices.request_tier1_per_1000), "request_1000"))},
        {"request_read", build::meter(providers::billed("request_read", "request", "operation",
                                                        dec(prices.request_tier2_per_1000), "request_1000"))},
        {"egress", std::move(egress)},
        {"free_operations", providers::free_operations_meter()},
    };
    if (prices.retrieval_gb) {
        profile.meters["retrieval"] = build::meter(providers::billed("retrieval", "retrieval_bytes", "byte", dec(*prices.retrieval_gb), "gb"));
    }
    for (const auto& [operation, meter_key] : kOperations) profile.operation_map[std::string(operation)] = build::op_map(std::string(meter_key));
    for (const auto& [operation, meter_key] : kVersioningOperations)
        profile.operation_map[std::string(operation)] = build::op_map(std::string(meter_key));
    if (minimums.days != 0 || minimums.bytes != 0) {
        build::StorageRuleSpec rule;
        if (minimums.days != 0) rule.min_days = minimums.days;
        if (minimums.bytes != 0) rule.min_object_bytes = minimums.bytes;
        profile.storage_rules = {build::storage_rule(rule)};
    }
    return profile;
}

}  // namespace

std::vector<RatingProfile> aws_s3_profiles(std::string_view payload, const ParseInputs& inputs) {
    std::vector<RatingProfile> profiles;
    for (const RegionPrices& region_prices : parse_snapshot(payload))
        for (const auto& [storage_class, prices] : region_prices.classes) profiles.push_back(aws_profile(region_prices, storage_class, inputs));
    return profiles;
}

}  // namespace vh::pricebot::parse
