// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/decimal.hpp"
#include "pricebot/models.hpp"
#include "pricebot/profile_builder.hpp"

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Shared by the page parsers (private to pricebot_parse).
namespace vh::pricebot::parse::providers {

inline Decimal dec(std::string_view text) { return Decimal::parse(text); }

// OPERATION_KEYS (price_bot/normalizer/rating_profile.py): the S3 calls Vaulthalla prices.
inline const std::vector<std::string>& operation_keys() {
    static const std::vector<std::string> keys{
        "ListObjectsV2",           "HeadObject", "GetObject",          "PutObject",    "CopyObject",
        "CreateMultipartUpload",   "UploadPart", "UploadPartCopy",     "CompleteMultipartUpload",
        "AbortMultipartUpload",    "DeleteObject", "LifecycleTransition", "RestoreObject",
    };
    return keys;
}

// {key: op_map(meter_key) for key in keys}
inline std::map<std::string, OperationMapEntry> all_to(const std::vector<std::string>& keys, const std::string& meter_key) {
    std::map<std::string, OperationMapEntry> out;
    for (const std::string& key : keys) out[key] = build::op_map(meter_key);
    return out;
}

// meter("free_operations", "request", "operation", "0", "operation")
inline Meter free_operations_meter() {
    build::MeterSpec spec;
    spec.key = "free_operations";
    spec.meter_type = "request";
    spec.unit = "operation";
    spec.rate = dec("0");
    spec.rate_unit = "operation";
    return build::meter(spec);
}

// meter(key, meter_type, unit, rate, rate_unit, billing_unit=rate_unit): the common shape.
inline build::MeterSpec billed(std::string key, std::string meter_type, std::string unit, const Decimal& rate, std::string rate_unit) {
    build::MeterSpec spec;
    spec.key = std::move(key);
    spec.meter_type = std::move(meter_type);
    spec.unit = std::move(unit);
    spec.rate = rate;
    spec.billing_unit = rate_unit;
    spec.rate_unit = std::move(rate_unit);
    return spec;
}

}  // namespace vh::pricebot::parse::providers
