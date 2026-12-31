#pragma once

#include "rtp/rtp_transport.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace gb28181 {

struct GatewayConfig {
    std::string sip_ip{"0.0.0.0"};
    uint16_t sip_port{5060};
    std::string sip_domain{"3402000000"};
    std::string sip_id{"34020000002000000001"};
    std::string public_ip{"127.0.0.1"};
    std::string password;

    uint64_t keepalive_timeout_ms{90000};
    uint64_t nonce_ttl_ms{30000};
    uint64_t catalog_refresh_ms{0};

    RtpTransportMode rtp_transport{RtpTransportMode::Udp};
    uint16_t rtp_port_min{10000};
    uint16_t rtp_port_max{20000};
    size_t rtp_reorder_window{64};
    uint64_t rtp_reorder_timeout_ms{40};

    uint64_t invite_timeout_ms{5000};
    uint64_t upstream_timeout_ms{10000};
    uint64_t idle_timeout_ms{15000};

    uint16_t http_port{8080};
    uint16_t rtsp_port{8554}; // 0 disables RTSP server in GatewayApp
    uint64_t rtsp_udp_session_timeout_ms{60000};
    size_t slow_client_max_bytes{4 * 1024 * 1024};
};

// Minimal .toml/.ini key-value loader (# comments, optional [section], quoted strings).
bool LoadConfigFromString(std::string_view content, GatewayConfig& out, std::string* err = nullptr);
bool LoadConfigFile(const std::string& path, GatewayConfig& out, std::string* err = nullptr);

} // namespace gb28181
