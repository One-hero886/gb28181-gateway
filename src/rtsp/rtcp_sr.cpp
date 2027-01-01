#include "rtsp/rtcp_sr.h"

namespace gb28181 {
namespace {

constexpr uint64_t kNtpUnixEpochOffsetSec = 2208988800ULL;

void WriteBe32(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

} // namespace

std::array<uint8_t, 28> BuildRtcpSr(const RtcpSrParams& params) {
    std::array<uint8_t, 28> sr{};
    sr[0] = 0x80u; // V=2, P=0, RC=0
    sr[1] = 0xC8u; // PT=200 (SR)
    sr[2] = 0x00u;
    sr[3] = 0x06u; // length = 6 (7 32-bit words = 28 bytes)

    const uint64_t unix_sec = params.wallclock_us / 1000000ULL;
    const uint64_t rem_us = params.wallclock_us % 1000000ULL;
    const uint32_t ntp_sec = static_cast<uint32_t>((unix_sec + kNtpUnixEpochOffsetSec) & 0xFFFFFFFFULL);
    const uint32_t ntp_frac = static_cast<uint32_t>(((rem_us << 32) / 1000000ULL) & 0xFFFFFFFFULL);

    WriteBe32(sr.data() + 4, params.ssrc);
    WriteBe32(sr.data() + 8, ntp_sec);
    WriteBe32(sr.data() + 12, ntp_frac);
    WriteBe32(sr.data() + 16, params.rtp_timestamp);
    WriteBe32(sr.data() + 20, params.packet_count);
    WriteBe32(sr.data() + 24, params.octet_count);
    return sr;
}

} // namespace gb28181
