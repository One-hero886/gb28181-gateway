#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gb28181 {

struct RtpFaultConfig {
    uint32_t reorder_pct{0};
    uint32_t loss_pct{0};
    uint32_t seed{42};
    size_t max_reorder_distance{4};
};

// Splits raw MPEG-PS bytes into Packs starting at 0x000001BA (leading garbage ignored).
std::vector<std::vector<uint8_t>> SplitPsIntoPacks(const uint8_t* data, size_t len);

// Packetizes one PS Pack into PT=96 RFC 3550 RTP packets (last packet has Marker=1).
// Advances seq_in_out with 16-bit unsigned wrap-around (65535 -> 0).
std::vector<std::vector<uint8_t>> PacketizePsPackToRtp(const uint8_t* pack,
                                                       size_t pack_len,
                                                       uint32_t ssrc,
                                                       uint16_t& seq_in_out,
                                                       uint32_t rtp_timestamp,
                                                       uint8_t payload_type = 96,
                                                       size_t max_payload_bytes = 1380);

// Applies deterministic local-window reorder and packet loss using std::mt19937(cfg.seed).
std::vector<std::vector<uint8_t>> ApplyDeterministicRtpFaults(
    std::vector<std::vector<uint8_t>> packets,
    const RtpFaultConfig& cfg);

// Adds delta_90k (mod 2^33) to all MPEG-2 PES PTS/DTS timestamps in a PS pack —
// video PES (0xE0..0xEF) and audio PES (0xC0..0xDF) alike — so looping a recorded
// .ps file keeps A/V timestamps advancing in lock-step (audio never jumps back)
// while preserving exact B-frame CTS.
void OffsetPsPackPesTimestamps(std::vector<uint8_t>& pack, int64_t delta_90k);

// Measures one loop cycle's 90kHz DTS span directly from PS packs (independent of playback --fps).
int64_t ComputePsLoopDuration90k(const std::vector<std::vector<uint8_t>>& packs,
                                 int64_t fallback_step_90k = 3600);

} // namespace gb28181
