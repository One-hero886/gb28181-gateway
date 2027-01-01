#pragma once

#include "media/media_frame.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gb28181 {

// Builds an RFC 4566 / RFC 6184 H.264 video-only RTSP DESCRIBE SDP.
// Extracts profile-level-id from sps[1..3] (fallback "42001F") and encodes
// sprop-parameter-sets=<base64(sps)>,<base64(pps)>.
std::string BuildRtspSdp(std::string_view session_name,
                         std::string_view server_ip,
                         const std::vector<uint8_t>& sps,
                         const std::vector<uint8_t>& pps,
                         uint8_t payload_type = 96,
                         std::string_view track_control = "trackID=0");

// Builds an H.264 (RFC 6184) or H.265 (RFC 7798, sprop-vps/sprop-sps/sprop-pps) RTSP DESCRIBE SDP.
std::string BuildRtspSdp(std::string_view session_name,
                         std::string_view server_ip,
                         const VideoConfig& config,
                         uint8_t payload_type = 96,
                         std::string_view track_control = "trackID=0");

} // namespace gb28181
