#include "sip/sdp.h"

#include <charconv>
#include <limits>
#include <string>

namespace gb28181 {
namespace {

std::string_view TrimLine(std::string_view s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    return s;
}

template <typename T>
bool ParseUint(std::string_view s, T& out) {
    if (s.empty()) {
        return false;
    }
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    uint64_t val = 0;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), val);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
        return false;
    }
    if (val > static_cast<uint64_t>(std::numeric_limits<T>::max())) {
        return false;
    }
    out = static_cast<T>(val);
    return true;
}

} // namespace

std::string FormatGbSsrc(uint32_t ssrc) {
    std::string digits = std::to_string(ssrc);
    if (digits.size() < 10) {
        digits.insert(0, 10 - digits.size(), '0');
    }
    return digits;
}

bool ParseGbSsrc(std::string_view y_val, uint32_t& ssrc_out) {
    y_val = TrimLine(y_val);
    if (y_val.size() != 10) {
        return false;
    }
    return ParseUint(y_val, ssrc_out);
}

std::string BuildGbInviteSdp(std::string_view server_id,
                             std::string_view device_id,
                             std::string_view public_ip,
                             uint16_t rtp_port,
                             uint32_t ssrc,
                             RtpTransportMode transport) {
    std::string sdp;
    sdp.reserve(288);
    sdp += "v=0\r\n";
    sdp += "o=";
    sdp.append(server_id.empty() ? device_id : server_id);
    sdp += " 0 0 IN IP4 ";
    sdp.append(public_ip);
    sdp += "\r\n";
    sdp += "s=Play\r\n";
    sdp += "u=";
    sdp.append(device_id);
    sdp += ":0\r\n";
    sdp += "c=IN IP4 ";
    sdp.append(public_ip);
    sdp += "\r\n";
    sdp += "t=0 0\r\n";
    sdp += "m=video ";
    sdp += std::to_string(rtp_port);
    if (transport == RtpTransportMode::TcpPassive) {
        sdp += " TCP/RTP/AVP 96\r\n";
    } else {
        sdp += " RTP/AVP 96\r\n";
    }
    sdp += "a=recvonly\r\n";
    sdp += "a=rtpmap:96 PS/90000\r\n";
    if (transport == RtpTransportMode::TcpPassive) {
        sdp += "a=setup:passive\r\n";
        sdp += "a=connection:new\r\n";
    }
    sdp += "y=";
    sdp += FormatGbSsrc(ssrc);
    sdp += "\r\n";
    return sdp;
}

bool ParseGbSdp(std::string_view sdp, GbSdpInfo& out) {
    out = GbSdpInfo{};
    if (sdp.empty()) {
        return false;
    }

    enum class Section { Session, Video, OtherMedia };
    Section section = Section::Session;
    bool has_c = false;
    bool has_m = false;
    size_t pos = 0;
    while (pos < sdp.size()) {
        const size_t nl = sdp.find('\n', pos);
        const std::string_view raw_line =
            (nl == std::string_view::npos) ? sdp.substr(pos) : sdp.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? sdp.size() : (nl + 1);

        const std::string_view line = TrimLine(raw_line);
        if (line.size() < 2 || line[1] != '=') {
            continue;
        }
        const char type = line[0];
        const std::string_view val = line.substr(2);

        if (type == 's' && section == Section::Session) {
            out.session_name.assign(val);
        } else if (type == 'u' && section == Section::Session) {
            out.uri.assign(val);
        } else if (type == 'c' && section != Section::OtherMedia) {
            // c=IN IP4 <ip>
            constexpr std::string_view kPrefix = "IN IP4 ";
            if (val.size() > kPrefix.size() && val.substr(0, kPrefix.size()) == kPrefix) {
                std::string_view ip = val.substr(kPrefix.size());
                const size_t slash = ip.find('/');
                if (slash != std::string_view::npos) {
                    ip = ip.substr(0, slash);
                }
                if (!ip.empty()) {
                    out.ip.assign(ip);
                    has_c = true;
                }
            }
        } else if (type == 'm') {
            // m=video <port> RTP/AVP <pt>
            constexpr std::string_view kVideo = "video ";
            if (val.size() > kVideo.size() && val.substr(0, kVideo.size()) == kVideo) {
                section = Section::Video;
                const std::string_view rest = val.substr(kVideo.size());
                const size_t sp1 = rest.find(' ');
                if (sp1 == std::string_view::npos) {
                    continue;
                }
                uint16_t port = 0;
                if (!ParseUint(rest.substr(0, sp1), port)) {
                    continue;
                }
                const size_t sp2 = rest.find(' ', sp1 + 1);
                if (sp2 == std::string_view::npos) {
                    continue;
                }
                const std::string_view proto = rest.substr(sp1 + 1, sp2 - sp1 - 1);
                RtpTransportMode parsed_transport = RtpTransportMode::Udp;
                if (proto == "TCP/RTP/AVP") {
                    parsed_transport = RtpTransportMode::TcpPassive;
                } else if (proto == "RTP/AVP") {
                    if (port == 0) {
                        continue;
                    }
                    parsed_transport = RtpTransportMode::Udp;
                } else {
                    continue;
                }
                std::string_view pt_sv = rest.substr(sp2 + 1);
                const size_t sp3 = pt_sv.find(' ');
                if (sp3 != std::string_view::npos) {
                    pt_sv = pt_sv.substr(0, sp3);
                }
                uint8_t pt = 0;
                if (!ParseUint(pt_sv, pt)) {
                    continue;
                }
                out.port = port;
                out.payload_type = pt;
                out.transport = parsed_transport;
                has_m = true;
            } else {
                section = Section::OtherMedia;
            }
        } else if (type == 'a' && section != Section::OtherMedia) {
            if (val == "recvonly" || val == "sendonly" || val == "sendrecv") {
                out.direction.assign(val);
            } else if (val.substr(0, 6) == "setup:") {
                out.setup.assign(val.substr(6));
            } else if (val.substr(0, 11) == "connection:") {
                out.connection.assign(val.substr(11));
            } else if (val.substr(0, 7) == "rtpmap:") {
                // a=rtpmap:<pt> <codec>/<clock_rate>
                const std::string_view rest = val.substr(7);
                const size_t sp = rest.find(' ');
                if (sp != std::string_view::npos) {
                    uint8_t pt = 0;
                    if (ParseUint(rest.substr(0, sp), pt) && (!has_m || pt == out.payload_type)) {
                        const std::string_view enc = rest.substr(sp + 1);
                        const size_t slash = enc.find('/');
                        if (slash != std::string_view::npos) {
                            uint32_t rate = 0;
                            if (ParseUint(enc.substr(slash + 1), rate)) {
                                out.codec.assign(enc.substr(0, slash));
                                out.clock_rate = rate;
                            }
                        }
                    }
                }
            }
        } else if (type == 'y') {
            uint32_t ssrc = 0;
            if (ParseGbSsrc(val, ssrc)) {
                out.ssrc = ssrc;
                out.has_ssrc = true;
            }
        }
    }

    return has_c && has_m;
}

} // namespace gb28181
