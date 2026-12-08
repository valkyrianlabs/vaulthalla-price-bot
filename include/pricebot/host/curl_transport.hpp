// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/transport.hpp"

#include <chrono>
#include <string>

// The hosted daemon's Transport (pricebot-host, never linked into the server): libcurl with TLS verification on (peer
// and host name, the system's CA store), HTTPS only, redirects limited to kMaxRedirects and to HTTPS, a generic user
// agent, the size cap enforced both from Content-Length and while receiving, and a whole-transfer timeout. Refuses any
// URL that is not a compiled-in source (sources::is_allowed_url).
namespace vh::pricebot::host {

class CurlTransport final : public Transport {
public:
    static constexpr long kMaxRedirects = 5;
    static constexpr std::chrono::seconds kConnectTimeout{15};

    // The user agent names the software only: "vaulthalla-price-bot/<version>".
    CurlTransport();
    ~CurlTransport() override;
    CurlTransport(const CurlTransport&) = delete;
    CurlTransport& operator=(const CurlTransport&) = delete;

    [[nodiscard]] std::expected<FetchInfo, FetchFailure> get(std::string_view url, const FetchLimits& limits,
                                                             const BodySink& sink) override;

    [[nodiscard]] const std::string& user_agent() const { return user_agent_; }

private:
    std::string user_agent_;
};

}  // namespace vh::pricebot::host
