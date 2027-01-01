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

std::string BuildRtspSdp(std::string_view session_name,
                         std::string_view server_ip,
                         const VideoConfig& config,
                         uint8_t payload_type,
                         std::string_view track_control) {
    std::string sdp;
    if (config.video_codec != VideoCodec::H265) {
        sdp = BuildRtspSdp(session_name, server_ip, config.sps, config.pps,
                           payload_type, track_control);
    } else {
        const std::string name = SanitizeSdpValue(session_name, "gb28181");
        const std::string ip = SanitizeSdpValue(server_ip, "0.0.0.0");
        const std::string ctrl = SanitizeSdpValue(track_control, "trackID=0");
        const std::string pt_str = std::to_string(static_cast<unsigned>(payload_type & 0x7F));

        sdp.reserve(448);
        sdp += "v=0\r\n";
        sdp += "o=- 0 0 IN IP4 " + ip + "\r\n";
        sdp += "s=" + name + "\r\n";
        sdp += "c=IN IP4 0.0.0.0\r\n";
        sdp += "t=0 0\r\n";
        sdp += "a=control:*\r\n";
        sdp += "m=video 0 RTP/AVP " + pt_str + "\r\n";
        sdp += "a=rtpmap:" + pt_str + " H265/90000\r\n";

        std::string fmtp;
        auto append_sprop = [&](std::string_view key, const std::vector<uint8_t>& nalu) {
            if (nalu.empty()) {
                return;
            }
            if (!fmtp.empty()) {
                fmtp += "; ";
            }
            fmtp.append(key.data(), key.size());
            fmtp.push_back('=');
            fmtp += Base64Encode(nalu);
        };
        append_sprop("sprop-vps", config.vps);
        append_sprop("sprop-sps", config.sps);
        append_sprop("sprop-pps", config.pps);
        if (!fmtp.empty()) {
            sdp += "a=fmtp:" + pt_str + " " + fmtp + "\r\n";
        }
        sdp += "a=control:" + ctrl + "\r\n";
    }

    if (config.audio_codec == AudioCodec::G711A) {
        sdp += "m=audio 0 RTP/AVP 8\r\n";
        sdp += "a=rtpmap:8 PCMA/8000\r\n";
        sdp += "a=control:trackID=1\r\n";
    } else if (config.audio_codec == AudioCodec::G711U) {
        sdp += "m=audio 0 RTP/AVP 0\r\n";
        sdp += "a=rtpmap:0 PCMU/8000\r\n";
        sdp += "a=control:trackID=1\r\n";
    }
    return sdp;
}

} // namespace gb28181
