#pragma once

#include "rtp/rtp_transport.h"

#include <optional>
#include <string_view>

namespace gb28181 {

inline char ToLowerAscii(char c) {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

inline bool IsAsciiCtl(char c) {
    const auto u = static_cast<unsigned char>(c);
    return u < 0x20u || u == 0x7Fu;
}

inline bool IsHeaderNameChar(char c) {
    const auto u = static_cast<unsigned char>(c);
    return u > 0x20u && u < 0x7Fu && c != ':';
}

inline bool ContainsPercentHex(std::string_view s, char hi, char lo) {
    for (size_t i = 0; i + 2 < s.size(); ++i) {
        if (s[i] == '%' &&
            ToLowerAscii(s[i + 1]) == hi &&
            ToLowerAscii(s[i + 2]) == lo) {
            return true;
        }
    }
    return false;
}

// Shared path-traversal and control-character guard for HTTP-FLV and RTSP routes.
inline bool HasUnsafeUrlPath(std::string_view path) {
    if (path.empty() || path.front() != '/') {
        return true;
    }
    for (char c : path) {
        if (c == '\\' || IsAsciiCtl(c)) {
            return true;
        }
    }
    if (path.find("..") != std::string_view::npos) {
        return true;
    }
    if (ContainsPercentHex(path, '2', 'e') ||
        ContainsPercentHex(path, '2', 'f') ||
        ContainsPercentHex(path, '5', 'c') ||
        ContainsPercentHex(path, '0', '0')) {
        return true;
    }
    return false;
}

// Parses optional "transport=tcp|udp" from a raw URL query string (without leading '?').
// Returns false if "transport" is present with an invalid/empty value.
inline bool ParseTransportQueryString(std::string_view query,
                                      std::optional<RtpTransportMode>& out) {
    out.reset();
    while (!query.empty()) {
        const size_t amp = query.find('&');
        const std::string_view pair =
            (amp == std::string_view::npos) ? query : query.substr(0, amp);
        query = (amp == std::string_view::npos) ? std::string_view{} : query.substr(amp + 1);
        if (pair.empty()) {
            continue;
        }
        const size_t eq = pair.find('=');
        const std::string_view key = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
        if (key == "transport") {
            if (eq == std::string_view::npos) {
                return false;
            }
            const auto mode = ParseQueryRtpTransportMode(pair.substr(eq + 1));
            if (!mode.has_value()) {
                return false;
            }
            out = *mode;
        }
    }
    return true;
}

} // namespace gb28181
