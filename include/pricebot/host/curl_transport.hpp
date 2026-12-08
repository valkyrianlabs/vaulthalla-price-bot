// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include "pricebot/stop.hpp"
#include "pricebot/transport.hpp"

#include <chrono>
#include <string>

// The hosted daemon's Transport (pricebot-host, never linked into the server): libcurl with TLS verification on (peer
// and host name, the system's CA store), HTTPS only, redirects limited to kMaxRedirects and to HTTPS, a generic user
// agent, the size cap enforced both from Content-Length and while receiving, and a whole-transfer timeout. Refuses any
// URL that is not a compiled-in source (sources::is_allowed_url). Given a stop signal, a transfer ends within about a
// second of a stop request even while no data arrives (libcurl's progress callback), and none starts after one.
namespace vh::pricebot::host {

// Where libcurl looks for CA certificates by default (CURLINFO_CAINFO, CURLINFO_CAPATH; empty when it has none). Also
// initialises libcurl, and through it OpenSSL's configuration: the sandbox (sandbox.hpp) asks before confining, so
// neither is read afterwards.
struct CaLocations {
    std::string file;
    std::string path;
};
[[nodiscard]] CaLocations default_ca_locations();

class CurlTransport final : public Transport {
public:
    static constexpr long kMaxRedirects = 5;
    static constexpr std::chrono::seconds kConnectTimeout{15};

    // The user agent names the software only: "vaulthalla-price-bot/<version>". `stop` must outlive the transport.
    explicit CurlTransport(const StopSignal* stop = nullptr);
    ~CurlTransport() override;
    CurlTransport(const CurlTransport&) = delete;
    CurlTransport& operator=(const CurlTransport&) = delete;

    [[nodiscard]] std::expected<FetchInfo, FetchFailure> get(std::string_view url, const FetchLimits& limits,
                                                             const BodySink& sink) override;

    [[nodiscard]] const std::string& user_agent() const { return user_agent_; }

private:
    std::string user_agent_;
    const StopSignal* stop_{nullptr};
};

}  // namespace vh::pricebot::host
