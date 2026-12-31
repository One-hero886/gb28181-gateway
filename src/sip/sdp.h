#pragma once

#include "rtp/rtp_transport.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace gb28181 {

struct GbSdpInfo {
    std::string session_name;
    std::string uri;
    std::string ip;
    uint16_t port{0};
    uint8_t payload_type{0};
    std::string codec;
    uint32_t clock_rate{0};
    uint32_t ssrc{0};
    bool has_ssrc{false};
    std::string direction;  // "recvonly" / "sendonly" / "sendrecv"
    RtpTransportMode transport{RtpTransportMode::Udp};
    std::string setup;      // "passive" / "active" / "actpass"
    std::string connection; // "new" / "existing"
};

// Formats uint32_t SSRC as 10-digit zero-padded decimal (e.g. 100000001 -> "0100000001").
std::string FormatGbSsrc(uint32_t ssrc);

// Parses strictly 10-digit decimal GB28181 y= SSRC into uint32_t.
bool ParseGbSsrc(std::string_view y_val, uint32_t& ssrc_out);

// Builds GB/T 28181 real-time Play INVITE SDP (UDP RTP/AVP or TCP Passive TCP/RTP/AVP).
std::string BuildGbInviteSdp(std::string_view server_id,
                             std::string_view device_id,
                             std::string_view public_ip,
                             uint16_t rtp_port,
                             uint32_t ssrc,
                             RtpTransportMode transport = RtpTransportMode::Udp);

// Parses GB/T 28181 SDP body (requires valid c=IN IP4 and m=video; extracts optional y= SSRC).
bool ParseGbSdp(std::string_view sdp, GbSdpInfo& out);

} // namespace gb28181
