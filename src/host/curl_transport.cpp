// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/host/curl_transport.hpp"

#include "pricebot/sources.hpp"
#include "pricebot/version.hpp"

#include <curl/curl.h>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace vh::pricebot::host {

namespace {

struct EasyFree {
    void operator()(CURL* curl) const { curl_easy_cleanup(curl); }
};
struct SlistFree {
    void operator()(curl_slist* list) const { curl_slist_free_all(list); }
};

struct Transfer {
    CURL* curl{nullptr};
    const BodySink* sink{nullptr};
    const StopSignal* stop{nullptr};
    std::size_t max_bytes{0};
    std::size_t received{0};
    bool too_large{false};
    bool aborted{false};
    bool stopped{false};
    bool status_checked{false};
    bool deliver{false};
};

// libcurl calls this from C: nothing may throw out of it.
std::size_t on_body(char* data, std::size_t size, std::size_t count, void* user) noexcept {
    auto& transfer = *static_cast<Transfer*>(user);
    const std::size_t length = size * count;
    if (!transfer.status_checked) {
        long status = 0;
        curl_easy_getinfo(transfer.curl, CURLINFO_RESPONSE_CODE, &status);
        transfer.deliver = status >= 200 && status <= 299;  // an error page is never handed to the parser
        transfer.status_checked = true;
    }
    if (!transfer.deliver) return length;
    transfer.received += length;
    if (transfer.received > transfer.max_bytes) {
        transfer.too_large = true;
        return 0;
    }
    try {
        if (!(*transfer.sink)(std::string_view(data, length))) {
            transfer.aborted = true;
            return 0;
        }
    } catch (...) {
        transfer.aborted = true;
        return 0;
    }
    return length;
}

// Called about once a second even while nothing arrives: a nonzero return aborts the transfer.
int on_progress(void* user, curl_off_t /*dltotal*/, curl_off_t /*dlnow*/, curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) noexcept {
    auto& transfer = *static_cast<Transfer*>(user);
    if (transfer.stop != nullptr && transfer.stop->stop_requested()) {
        transfer.stopped = true;
        return 1;
    }
    return 0;
}

void global_init() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) throw std::runtime_error("curl_global_init failed");
    });
}

FetchFailure::Kind kind_of(CURLcode code) {
    switch (code) {
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY:
        case CURLE_COULDNT_CONNECT:
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CACERT_BADFILE:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_GOT_NOTHING: return FetchFailure::Kind::connect;
        case CURLE_OPERATION_TIMEDOUT: return FetchFailure::Kind::timeout;
        case CURLE_FILESIZE_EXCEEDED: return FetchFailure::Kind::too_large;
        default: return FetchFailure::Kind::protocol;
    }
}

}  // namespace

CaLocations default_ca_locations() {
    global_init();
    CaLocations out;
    const std::unique_ptr<CURL, EasyFree> curl(curl_easy_init());
    if (!curl) return out;
    char* text = nullptr;
    if (curl_easy_getinfo(curl.get(), CURLINFO_CAINFO, &text) == CURLE_OK && text != nullptr) out.file = text;
    text = nullptr;
    if (curl_easy_getinfo(curl.get(), CURLINFO_CAPATH, &text) == CURLE_OK && text != nullptr) out.path = text;
    return out;
}

CurlTransport::CurlTransport(const StopSignal* stop)
    : user_agent_("vaulthalla-price-bot/" + std::string(version())), stop_(stop) {
    global_init();
}

CurlTransport::~CurlTransport() = default;

std::expected<FetchInfo, FetchFailure> CurlTransport::get(std::string_view url, const FetchLimits& limits,
                                                          const BodySink& sink) {
    if (!sources::is_allowed_url(url))
        return std::unexpected(FetchFailure{FetchFailure::Kind::not_allowed, std::string(url) + " is not a compiled-in pricing source", 0});
    if (stop_ != nullptr && stop_->stop_requested())
        return std::unexpected(FetchFailure{FetchFailure::Kind::aborted, "stopping", 0});
    std::unique_ptr<CURL, EasyFree> curl(curl_easy_init());
    if (!curl) return std::unexpected(FetchFailure{FetchFailure::Kind::protocol, "curl_easy_init failed", 0});
    std::unique_ptr<curl_slist, SlistFree> headers(
        curl_slist_append(nullptr, "Accept: application/json,text/markdown,text/html;q=0.9,*/*;q=0.8"));

    const std::string target(url);
    Transfer transfer{.curl = curl.get(), .sink = &sink, .stop = stop_, .max_bytes = limits.max_bytes};
    char error_buffer[CURL_ERROR_SIZE] = {};
    CURL* h = curl.get();
    curl_easy_setopt(h, CURLOPT_URL, target.c_str());
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, error_buffer);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, kMaxRedirects);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, user_agent_.c_str());
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");  // decoded bytes count against the cap (no decompression bombs)
    curl_easy_setopt(h, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(limits.max_bytes));
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, static_cast<long>(limits.timeout.count()));
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(kConnectTimeout).count()));
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, &on_body);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &transfer);
    if (stop_ != nullptr) {
        curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, &on_progress);
        curl_easy_setopt(h, CURLOPT_XFERINFODATA, &transfer);
        curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    }

    const CURLcode code = curl_easy_perform(h);
    if (transfer.too_large || code == CURLE_FILESIZE_EXCEEDED)
        return std::unexpected(FetchFailure{FetchFailure::Kind::too_large,
                                            target + " exceeded " + std::to_string(limits.max_bytes) + " bytes", 0});
    if (transfer.stopped)
        return std::unexpected(FetchFailure{FetchFailure::Kind::aborted, "stopping: the download of " + target + " was abandoned", 0});
    if (transfer.aborted)
        return std::unexpected(FetchFailure{FetchFailure::Kind::aborted, "the receiver stopped the download of " + target, 0});
    if (code != CURLE_OK) {
        const std::string detail = error_buffer[0] != '\0' ? error_buffer : curl_easy_strerror(code);
        return std::unexpected(FetchFailure{kind_of(code), detail + " (" + target + ")", 0});
    }

    FetchInfo info;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &info.http_status);
    if (info.http_status < 200 || info.http_status > 299)
        return std::unexpected(FetchFailure{FetchFailure::Kind::http_status,
                                            "HTTP " + std::to_string(info.http_status) + " for url '" + target + "'",
                                            info.http_status});
    char* content_type = nullptr;
    if (curl_easy_getinfo(h, CURLINFO_CONTENT_TYPE, &content_type) == CURLE_OK && content_type != nullptr)
        info.content_type = content_type;
    char* final_url = nullptr;
    if (curl_easy_getinfo(h, CURLINFO_EFFECTIVE_URL, &final_url) == CURLE_OK && final_url != nullptr) info.final_url = final_url;
    info.bytes = transfer.received;
    return info;
}

}  // namespace vh::pricebot::host
