#pragma once

#include "demux/ps_demuxer.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace gb28181_test {

inline void AppendBytes(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

inline void AppendPesTimestamp(std::vector<uint8_t>& out, uint8_t prefix_nibble, int64_t ts_33) {
    const uint64_t v = static_cast<uint64_t>(ts_33) & ((uint64_t{1} << 33) - 1);
    out.push_back(static_cast<uint8_t>((prefix_nibble << 4) | (((v >> 30) & 0x07) << 1) | 0x01));
    out.push_back(static_cast<uint8_t>((v >> 22) & 0xFF));
    out.push_back(static_cast<uint8_t>((((v >> 15) & 0x7F) << 1) | 0x01));
    out.push_back(static_cast<uint8_t>((v >> 7) & 0xFF));
    out.push_back(static_cast<uint8_t>(((v & 0x7F) << 1) | 0x01));
}

inline std::vector<uint8_t> BuildPes(uint8_t stream_id,
                                     std::optional<int64_t> pts_90k,
                                     std::optional<int64_t> dts_90k,
                                     const std::vector<uint8_t>& payload,
                                     bool zero_length = false) {
    std::vector<uint8_t> hdr_data;
    uint8_t flags2 = 0x00;
    if (pts_90k.has_value() && dts_90k.has_value()) {
        flags2 = 0xC0;
        AppendPesTimestamp(hdr_data, 0x03, *pts_90k);
        AppendPesTimestamp(hdr_data, 0x01, *dts_90k);
    } else if (pts_90k.has_value()) {
        flags2 = 0x80;
        AppendPesTimestamp(hdr_data, 0x02, *pts_90k);
    }

    const size_t body_len = 3 + hdr_data.size() + payload.size();
    const uint16_t pes_len = zero_length ? 0 : static_cast<uint16_t>(body_len);

    std::vector<uint8_t> pes = {
        0x00, 0x00, 0x01, stream_id,
        static_cast<uint8_t>((pes_len >> 8) & 0xFF),
        static_cast<uint8_t>(pes_len & 0xFF),
        0x80,
        flags2,
        static_cast<uint8_t>(hdr_data.size())
    };
    AppendBytes(pes, hdr_data);
    AppendBytes(pes, payload);
    return pes;
}

inline std::vector<uint8_t> SpecC1PackHeader(uint8_t stuffing = 0) {
    std::vector<uint8_t> pack = {
        0x00, 0x00, 0x01, 0xBA, 0x44, 0x00, 0x04, 0x00, 0x04, 0x01,
        0x86, 0x66, 0xCF, static_cast<uint8_t>(0xF8 | (stuffing & 0x07))
    };
    pack.insert(pack.end(), stuffing & 0x07, 0xFF);
    return pack;
}

inline std::vector<uint8_t> SpecC1SystemHeader() {
    return {0x00, 0x00, 0x01, 0xBB, 0x00, 0x09, 0xC3, 0x33, 0x67, 0x00, 0x21, 0xFF, 0xE2, 0xE0, 0xE6};
}

inline std::vector<uint8_t> SpecC1Psm() {
    return {
        0x00, 0x00, 0x01, 0xBC, 0x00, 0x12, 0xE1, 0xFF,
        0x00, 0x00, 0x00, 0x08,
        0x1B, 0xE0, 0x00, 0x00,
        0x90, 0xC0, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
}

inline void FeedInChunks(gb28181::PsDemuxer& demuxer,
                         const std::vector<uint8_t>& stream,
                         size_t chunk_size) {
    for (size_t off = 0; off < stream.size(); off += chunk_size) {
        const size_t n = std::min(chunk_size, stream.size() - off);
        demuxer.Feed(stream.data() + off, n);
    }
}

} // namespace gb28181_test
