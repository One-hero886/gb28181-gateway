#pragma once

#include <optional>
#include <string_view>

namespace gb28181 {

enum class RtpTransportMode {
    Udp,
    TcpPassive
};

inline const char* RtpTransportModeName(RtpTransportMode mode) {
    switch (mode) {
        case RtpTransportMode::Udp:        return "udp";
        case RtpTransportMode::TcpPassive: return "tcp_passive";
    }
    return "udp";
}

// Strict config parser (gateway.toml): accepts only "udp" | "tcp_passive".
inline std::optional<RtpTransportMode> ParseConfigRtpTransportMode(std::string_view raw) {
    if (raw == "udp") {
        return RtpTransportMode::Udp;
    }
    if (raw == "tcp_passive") {
        return RtpTransportMode::TcpPassive;
    }
    return std::nullopt;
}

// Strict HTTP query parser (?transport=): accepts only "udp" | "tcp".
inline std::optional<RtpTransportMode> ParseQueryRtpTransportMode(std::string_view raw) {
    if (raw == "udp") {
        return RtpTransportMode::Udp;
    }
    if (raw == "tcp") {
        return RtpTransportMode::TcpPassive;
    }
    return std::nullopt;
}

} // namespace gb28181
