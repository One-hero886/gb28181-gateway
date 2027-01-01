#pragma once

#include "media/stream_session.h"
#include "rtp/rtp_transport.h"
#include "sip/device_manager.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gb28181 {

inline constexpr size_t kDefaultMaxHttpHeaderBytes = 8192;

enum class HttpParseStatus {
    Incomplete,
    Complete,
    Invalid,
    TooLarge
};

struct HttpRequest {
    std::string method;
    std::string target;
    std::string path;
    std::string version;
};

enum class HttpRouteKind {
    LiveFlv,
    ApiStreams,
    IndexHtml,
    OptionsPreflight,
    BadRequest,
    NotFound,
    MethodNotAllowed
};

struct HttpRoute {
    HttpRouteKind kind{HttpRouteKind::NotFound};
    std::string device_id;
    std::optional<RtpTransportMode> transport_override;
    bool enable_audio{false};
};

// Incremental HTTP/1.1 request-header parser: handles partial TCP reads and rejects oversized/malformed headers.
HttpParseStatus ParseHttpRequest(std::string_view buf,
                                 HttpRequest& out,
                                 size_t& consumed,
                                 size_t max_header_bytes = kDefaultMaxHttpHeaderBytes);

// Validates path safety (no traversal/encoded traversal/NUL) and routes GET/OPTIONS requests.
HttpRoute RouteHttpRequest(const HttpRequest& req);

// Builds HTTP/1.1 200 OK FLV headers (chunked for HTTP/1.1, raw for HTTP/1.0) with CORS and no-cache.
std::string BuildFlvStreamResponseHeaders(bool chunked = true);

// Builds RFC 9110-compliant HTTP/1.1 204 No Content CORS preflight response (no Content-Length).
std::string BuildCorsPreflightResponse();

// Builds a complete HTTP/1.1 response with CORS, Cache-Control: no-cache, and exact Content-Length.
std::string BuildHttpResponse(
    int status_code,
    std::string_view reason,
    std::string_view content_type,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& extra_headers = {});

// Serializes devices[] and streams[] to deterministic, escaped JSON for GET /api/streams.
std::string BuildStreamsJson(const std::vector<DeviceSession>& devices,
                             const std::vector<StreamStatsSnapshot>& streams);

} // namespace gb28181
