// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <string>
#include <string_view>

// How refresh fetches a provider's pricing source. The hosted daemon uses libcurl (pricebot-host's CurlTransport); the
// server injects its own transport. Every URL asked for is one of the compiled-in sources (sources.hpp), and an
// implementation must refuse any other (is_allowed_source_url), verify TLS, limit redirects, stop past
// FetchLimits::max_bytes and give up after FetchLimits::timeout.
namespace vh::pricebot {

struct FetchLimits {
    std::size_t max_bytes;
    std::chrono::milliseconds timeout;
};

struct FetchFailure {
    enum class Kind {
        not_allowed,  // the URL is not a compiled-in source
        connect,      // DNS, TCP or TLS setup failed (TLS verification included)
        timeout,
        http_status,  // a response that is not 2xx
        too_large,    // the body passed max_bytes
        aborted,      // the receiver stopped the download (it reports its own reason)
        protocol,     // anything else the transport reports
    };
    Kind kind{Kind::protocol};
    std::string message;
    long http_status{0};

    // Whether trying again may help: connect, timeout, 429 and 5xx.
    [[nodiscard]] bool transient() const;
    // "<Type>: <message>", the form a failed refresh records (the reference records its exception type and message).
    [[nodiscard]] std::string describe() const;
};

struct FetchInfo {
    long http_status{0};
    std::string content_type;
    std::string final_url;
    std::size_t bytes{0};
};

// Receives the body chunk by chunk; returns false to stop the download (the fetch then fails with Kind::aborted).
using BodySink = std::function<bool(std::string_view chunk)>;

class Transport {
public:
    virtual ~Transport() = default;
    // One GET, the body streamed into `sink`. No retries: the caller decides (fetch_with_retries).
    [[nodiscard]] virtual std::expected<FetchInfo, FetchFailure> get(std::string_view url, const FetchLimits& limits,
                                                                     const BodySink& sink) = 0;
};

}  // namespace vh::pricebot
