#include "rtsp/rtsp_sdp.h"

#include "common/base64.h"

#include <cstdio>

namespace gb28181 {
namespace {

std::string SanitizeSdpValue(std::string_view input, std::string_view fallback) {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        if (c != '\r' && c != '\n' && c != '\0') {
            out.push_back(c);
        }
    }
    if (out.empty()) {
        out.assign(fallback.data(), fallback.size());
    }
    return out;
}

} // namespace

std::string BuildRtspSdp(std::string_view session_name,
                         std::string_view server_ip,
                         const std::vector<uint8_t>& sps,
                         const std::vector<uint8_t>& pps,
                         uint8_t payload_type,
                         std::string_view track_control) {
    const std::string name = SanitizeSdpValue(session_name, "gb28181");
    const std::string ip = SanitizeSdpValue(server_ip, "0.0.0.0");
    const std::string ctrl = SanitizeSdpValue(track_control, "trackID=0");
    const unsigned pt = static_cast<unsigned>(payload_type & 0x7F);

    char profile_buf[8] = "42001F";
    if (sps.size() >= 4) {
        std::snprintf(profile_buf, sizeof(profile_buf), "%02X%02X%02X",
                      static_cast<unsigned>(sps[1]),
                      static_cast<unsigned>(sps[2]),
                      static_cast<unsigned>(sps[3]));
    }

    const std::string pt_str = std::to_string(pt);
    std::string sdp;
    sdp.reserve(320);
    sdp += "v=0\r\n";
    sdp += "o=- 0 0 IN IP4 " + ip + "\r\n";
    sdp += "s=" + name + "\r\n";
    sdp += "c=IN IP4 0.0.0.0\r\n";
    sdp += "t=0 0\r\n";
    sdp += "a=control:*\r\n";
    sdp += "m=video 0 RTP/AVP " + pt_str + "\r\n";
    sdp += "a=rtpmap:" + pt_str + " H264/90000\r\n";
    sdp += "a=fmtp:" + pt_str + " packetization-mode=1;profile-level-id=" + profile_buf;
    if (!sps.empty() || !pps.empty()) {
        sdp += ";sprop-parameter-sets=";
        if (!sps.empty()) {
            sdp += Base64Encode(sps);
        }
        if (!sps.empty() && !pps.empty()) {
            sdp += ",";
        }
        if (!pps.empty()) {
            sdp += Base64Encode(pps);
        }
    }
    sdp += "\r\n";
    sdp += "a=control:" + ctrl + "\r\n";
    return sdp;
}

} // namespace gb28181
