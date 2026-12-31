#pragma once

#include "rtp/rtp_transport.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gb28181 {

inline constexpr size_t kDefaultMaxRtspHeaderBytes = 8192;
inline constexpr size_t kDefaultMaxRtspBodyBytes = 65536;

enum class RtspParseStatus {
    Incomplete,
    Complete,
    Invalid,
    TooLarge
};

struct RtspRequest {
    std::string method;
    std::string uri;
    std::string version;
    std::optional<uint32_t> cseq;
    std::string session;
    std::string transport;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::optional<std::string_view> GetHeader(std::string_view name) const;
};

enum class RtspRouteKind {
    Wildcard,   // OPTIONS *
    LiveStream, // /live/<20-digit-channel_id>[/][/trackID=0][?transport=tcp|udp]
    BadRequest,
    NotFound
};

struct RtspRoute {
    RtspRouteKind kind{RtspRouteKind::NotFound};
    std::string channel_id;
    std::optional<std::string> track_id;
    std::optional<RtpTransportMode> transport_override;
};

enum class RtspTransportKind {
    TcpInterleaved,
    UdpUnicast
};

struct RtspTransportSpec {
    RtspTransportKind kind{RtspTransportKind::TcpInterleaved};
    uint8_t interleaved_rtp_ch{0};
    uint8_t interleaved_rtcp_ch{1};
    uint16_t client_rtp_port{0};
    uint16_t client_rtcp_port{0};
};

// Incremental RTSP/1.0 request parser (handles partial reads, Content-Length, oversized/malformed rejection).
RtspParseStatus ParseRtspRequest(std::string_view buf,
                                 RtspRequest& out,
                                 size_t& consumed,
                                 size_t max_header_bytes = kDefaultMaxRtspHeaderBytes,
                                 size_t max_body_bytes = kDefaultMaxRtspBodyBytes);

// Consumes one RFC 2326 §10.12 '$' interleaved frame if buf starts with '$'.
RtspParseStatus TryConsumeRtspInterleaved(std::string_view buf,
                                          uint8_t& channel,
                                          std::string_view& payload,
                                          size_t& consumed);

// Appends one RFC 2326 §10.12 TCP interleaved frame: 0x24 <ch> <len_hi> <len_lo> <rtp_data>.
// Returns false if rtp_data is null with rtp_len > 0 or rtp_len > 65535.
bool AppendRtspInterleavedFrame(std::vector<uint8_t>& out,
                                uint8_t channel,
                                const uint8_t* rtp_data,
                                size_t rtp_len);

// Validates RTSP URI (rtsp://host[:port]/... or /... or *), blocks traversal/NUL/CTL,
// and extracts 20-digit channel_id, optional /trackID=0, and optional ?transport=tcp|udp.
RtspRoute RouteRtspUri(std::string_view uri);

// Parses RFC 2326 Transport header (supports comma-separated proposals; picks first supported unicast TCP or UDP).
std::optional<RtspTransportSpec> ParseRtspTransport(std::string_view transport_header);

// Builds an RTSP/1.0 response with CSeq, optional headers, and automatic Content-Length when body is non-empty.
std::string BuildRtspResponse(
    int status_code,
    std::string_view reason,
    uint32_t cseq,
    const std::vector<std::pair<std::string, std::string>>& headers = {},
    std::string_view body = {});

} // namespace gb28181
