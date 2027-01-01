#include "ps_rtp_packetizer.h"

#include <algorithm>
#include <cstring>
#include <random>
#include <utility>

namespace gb28181 {

namespace {

inline void WriteBe16(uint8_t* dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[1] = static_cast<uint8_t>(v & 0xFFu);
}

inline void WriteBe32(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

} // namespace

std::vector<std::vector<uint8_t>> SplitPsIntoPacks(const uint8_t* data, size_t len) {
    std::vector<std::vector<uint8_t>> packs;
    if (!data || len < 4) return packs;

    std::vector<size_t> offsets;
    for (size_t i = 0; i + 3 < len; ++i) {
        if (data[i] == 0x00 && data[i + 1] == 0x00 &&
            data[i + 2] == 0x01 && data[i + 3] == 0xBA) {
            offsets.push_back(i);
            i += 3;
        }
    }

    packs.reserve(offsets.size());
    for (size_t k = 0; k < offsets.size(); ++k) {
        const size_t start = offsets[k];
        const size_t end = (k + 1 < offsets.size()) ? offsets[k + 1] : len;
        packs.emplace_back(data + start, data + end);
    }
    return packs;
}

std::vector<std::vector<uint8_t>> PacketizePsPackToRtp(const uint8_t* pack,
                                                       size_t pack_len,
                                                       uint32_t ssrc,
                                                       uint16_t& seq_in_out,
                                                       uint32_t rtp_timestamp,
                                                       uint8_t payload_type,
                                                       size_t max_payload_bytes) {
    std::vector<std::vector<uint8_t>> packets;
    if (!pack || pack_len == 0 || max_payload_bytes == 0) return packets;

    const size_t pkt_count = (pack_len + max_payload_bytes - 1) / max_payload_bytes;
    packets.reserve(pkt_count);

    size_t offset = 0;
    while (offset < pack_len) {
        const size_t chunk = std::min(max_payload_bytes, pack_len - offset);
        const bool is_last = (offset + chunk == pack_len);

        std::vector<uint8_t> pkt(12 + chunk);
        pkt[0] = 0x80u; // V=2, P=0, X=0, CC=0
        pkt[1] = static_cast<uint8_t>((is_last ? 0x80u : 0x00u) | (payload_type & 0x7Fu));
        WriteBe16(pkt.data() + 2, seq_in_out);
        seq_in_out = static_cast<uint16_t>(seq_in_out + 1u);
        WriteBe32(pkt.data() + 4, rtp_timestamp);
        WriteBe32(pkt.data() + 8, ssrc);
        std::memcpy(pkt.data() + 12, pack + offset, chunk);

        packets.push_back(std::move(pkt));
        offset += chunk;
    }
    return packets;
}

std::vector<std::vector<uint8_t>> ApplyDeterministicRtpFaults(
    std::vector<std::vector<uint8_t>> packets,
    const RtpFaultConfig& cfg) {
    if (packets.empty()) return packets;

    std::mt19937 rng(cfg.seed);
    std::uniform_int_distribution<uint32_t> pct_dist(0, 99);

    const uint32_t reorder_pct = std::min<uint32_t>(cfg.reorder_pct, 100);
    if (reorder_pct > 0 && packets.size() > 1) {
        const size_t max_dist_cfg = std::max<size_t>(1, cfg.max_reorder_distance);
        std::vector<uint8_t> swapped(packets.size(), 0);
        for (size_t i = 0; i + 1 < packets.size(); ++i) {
            if (swapped[i]) continue;
            if (pct_dist(rng) < reorder_pct) {
                const size_t max_dist = std::min(max_dist_cfg, packets.size() - 1 - i);
                std::uniform_int_distribution<size_t> dist_picker(1, max_dist);
                const size_t j = i + dist_picker(rng);
                if (!swapped[j]) {
                    std::swap(packets[i], packets[j]);
                    swapped[i] = 1;
                    swapped[j] = 1;
                }
            }
        }
    }

    const uint32_t loss_pct = std::min<uint32_t>(cfg.loss_pct, 100);
    if (loss_pct > 0) {
        std::vector<std::vector<uint8_t>> kept;
        kept.reserve(packets.size());
        for (auto& pkt : packets) {
            if (pct_dist(rng) >= loss_pct) {
                kept.push_back(std::move(pkt));
            }
        }
        return kept;
    }

    return packets;
}

namespace {

bool DecodePesTs33(const uint8_t* p, int64_t& out) {
    if ((p[0] & 0x01u) == 0 || (p[2] & 0x01u) == 0 || (p[4] & 0x01u) == 0) {
        return false;
    }
    uint64_t ts = 0;
    ts |= (static_cast<uint64_t>(p[0] & 0x0Eu) << 29);
    ts |= (static_cast<uint64_t>(p[1]) << 22);
    ts |= (static_cast<uint64_t>(p[2] & 0xFEu) << 14);
    ts |= (static_cast<uint64_t>(p[3]) << 7);
    ts |= (static_cast<uint64_t>(p[4] & 0xFEu) >> 1);
    out = static_cast<int64_t>(ts);
    return true;
}

void AddPesTs33(uint8_t* p, int64_t delta_90k) {
    int64_t ts = 0;
    if (!DecodePesTs33(p, ts)) {
        return;
    }
    const uint8_t prefix = p[0] & 0xF0u;
    constexpr uint64_t kMask33 = (uint64_t{1} << 33) - 1;
    const uint64_t next = (static_cast<uint64_t>(ts) + static_cast<uint64_t>(delta_90k)) & kMask33;

    p[0] = static_cast<uint8_t>(prefix | (((next >> 30) & 0x07u) << 1) | 0x01u);
    p[1] = static_cast<uint8_t>((next >> 22) & 0xFFu);
    p[2] = static_cast<uint8_t>((((next >> 15) & 0x7Fu) << 1) | 0x01u);
    p[3] = static_cast<uint8_t>((next >> 7) & 0xFFu);
    p[4] = static_cast<uint8_t>(((next & 0x7Fu) << 1) | 0x01u);
}

bool ExtractFirstVideoPesDts(const std::vector<uint8_t>& pack, int64_t& dts_out) {
    for (size_t i = 0; i + 9 <= pack.size(); ++i) {
        if (pack[i] == 0x00 && pack[i + 1] == 0x00 && pack[i + 2] == 0x01 &&
            pack[i + 3] >= 0xE0 && pack[i + 3] <= 0xEF &&
            (pack[i + 6] & 0xC0u) == 0x80u) {
            const uint8_t flags = (pack[i + 7] >> 6) & 0x03u;
            const uint8_t hdr_len = pack[i + 8];
            if (flags == 0x03u && hdr_len >= 10 && i + 19 <= pack.size()) {
                return DecodePesTs33(pack.data() + i + 14, dts_out);
            }
            if (flags == 0x02u && hdr_len >= 5 && i + 14 <= pack.size()) {
                return DecodePesTs33(pack.data() + i + 9, dts_out);
            }
        }
    }
    return false;
}

bool IsPesStreamId(uint8_t id) {
    // ISO/IEC 13818-1 Table 2-18: 0xC0..0xDF audio PES, 0xE0..0xEF video PES.
    return (id >= 0xC0 && id <= 0xDF) || (id >= 0xE0 && id <= 0xEF);
}

} // namespace

void OffsetPsPackPesTimestamps(std::vector<uint8_t>& pack, int64_t delta_90k) {
    if (delta_90k == 0 || pack.size() < 14) return;
    for (size_t i = 0; i + 9 <= pack.size(); ++i) {
        if (pack[i] == 0x00 && pack[i + 1] == 0x00 && pack[i + 2] == 0x01 &&
            IsPesStreamId(pack[i + 3]) &&
            (pack[i + 6] & 0xC0u) == 0x80u) {
            const uint8_t pts_dts_flags = (pack[i + 7] >> 6) & 0x03u;
            const uint8_t hdr_len = pack[i + 8];
            if (pts_dts_flags == 0x02u && hdr_len >= 5 && i + 14 <= pack.size()) {
                AddPesTs33(pack.data() + i + 9, delta_90k);
                i += 13;
            } else if (pts_dts_flags == 0x03u && hdr_len >= 10 && i + 19 <= pack.size()) {
                AddPesTs33(pack.data() + i + 9, delta_90k);
                AddPesTs33(pack.data() + i + 14, delta_90k);
                i += 18;
            }
        }
    }
}

int64_t ComputePsLoopDuration90k(const std::vector<std::vector<uint8_t>>& packs,
                                 int64_t fallback_step_90k) {
    if (packs.empty()) return 0;
    const int64_t safe_step = (fallback_step_90k > 0) ? fallback_step_90k : 3600;
    int64_t first_dts = 0;
    int64_t prev_dts = 0;
    int64_t last_dts = 0;
    int64_t step = safe_step;
    bool have_first = false;
    bool have_step = false;
    for (const auto& p : packs) {
        int64_t dts = 0;
        if (!ExtractFirstVideoPesDts(p, dts)) continue;
        if (!have_first) {
            first_dts = dts;
            prev_dts = dts;
            last_dts = dts;
            have_first = true;
        } else {
            if (!have_step && dts > prev_dts) {
                step = dts - prev_dts;
                have_step = true;
            }
            if (dts > last_dts) {
                last_dts = dts;
            }
            prev_dts = dts;
        }
    }
    if (have_first && last_dts >= first_dts) {
        return (last_dts - first_dts) + step;
    }
    return static_cast<int64_t>(packs.size()) * safe_step;
}

} // namespace gb28181
