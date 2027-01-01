#pragma once

#include <array>
#include <cstdint>

namespace gb28181 {

struct RtcpSrParams {
    uint32_t ssrc{0};
    uint64_t wallclock_us{0}; // Unix epoch microseconds
    uint32_t rtp_timestamp{0};
    uint32_t packet_count{0};
    uint32_t octet_count{0};
};

// Builds a fixed 28-byte RFC 3550 §6.4.1 RTCP Sender Report (V=2, RC=0, PT=200, length=6).
std::array<uint8_t, 28> BuildRtcpSr(const RtcpSrParams& params);

} // namespace gb28181
