#pragma once

#include "demux/h264_utils.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gb28181 {

constexpr uint8_t kH265NalTrailN    = 0;
constexpr uint8_t kH265NalTrailR    = 1;
constexpr uint8_t kH265NalBlaWLp    = 16;
constexpr uint8_t kH265NalBlaWRadl  = 17;
constexpr uint8_t kH265NalBlaNLp    = 18;
constexpr uint8_t kH265NalIdrWRadl  = 19;
constexpr uint8_t kH265NalIdrNLp    = 20;
constexpr uint8_t kH265NalCraNut    = 21;
constexpr uint8_t kH265NalVps       = 32;
constexpr uint8_t kH265NalSps       = 33;
constexpr uint8_t kH265NalPps       = 34;
constexpr uint8_t kH265NalAud       = 35;
constexpr uint8_t kH265NalPrefixSei = 39;
constexpr uint8_t kH265NalSuffixSei = 40;

constexpr uint8_t H265NalType(uint8_t header_byte0) {
    return static_cast<uint8_t>((header_byte0 >> 1) & 0x3Fu);
}

constexpr bool IsH265VclNal(uint8_t nal_type) {
    return nal_type <= 31u;
}

constexpr bool IsH265IrapNal(uint8_t nal_type) {
    return nal_type >= kH265NalBlaWLp && nal_type <= kH265NalCraNut;
}

constexpr bool IsH265AuPrefixNal(uint8_t nal_type) {
    return nal_type == kH265NalVps || nal_type == kH265NalSps ||
           nal_type == kH265NalPps || nal_type == kH265NalAud ||
           nal_type == kH265NalPrefixSei;
}

// ISO/IEC 23008-2 §7.3.6.1: first_slice_segment_in_pic_flag is bit 7 of byte 2 (first byte after 2B NAL header).
inline bool IsH265FirstSlice(const uint8_t* nalu, size_t len) {
    return nalu != nullptr && len >= 3 && (nalu[2] & 0x80u) != 0;
}

struct H265NaluView {
    const uint8_t* data{nullptr};
    size_t size{0};
    uint8_t nal_type{0};
};

struct H265HvccFrame {
    bool is_keyframe{false};
    std::vector<uint8_t> vps;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    std::vector<uint8_t> hvcc_payload;
};

inline std::vector<H265NaluView> SplitH265AnnexBNalus(const uint8_t* data, size_t size) {
    std::vector<H265NaluView> out;
    const auto raw = SplitAnnexBNalus(data, size);
    out.reserve(raw.size());
    for (const auto& n : raw) {
        if (n.size < 2) {
            continue; // HEVC NAL unit header is strictly 2 bytes
        }
        out.push_back(H265NaluView{n.data, n.size, H265NalType(n.data[0])});
    }
    return out;
}

inline H265HvccFrame AnnexBToHvcc(const uint8_t* data, size_t size) {
    H265HvccFrame result;
    const auto nalus = SplitH265AnnexBNalus(data, size);
    if (nalus.empty()) {
        return result;
    }

    result.hvcc_payload.reserve(size);
    for (const auto& n : nalus) {
        if (n.nal_type == kH265NalVps) {
            result.vps.assign(n.data, n.data + n.size);
        } else if (n.nal_type == kH265NalSps) {
            result.sps.assign(n.data, n.data + n.size);
        } else if (n.nal_type == kH265NalPps) {
            result.pps.assign(n.data, n.data + n.size);
        } else if (n.nal_type == kH265NalAud) {
            continue;
        } else {
            if (IsH265IrapNal(n.nal_type)) {
                result.is_keyframe = true;
            }
            AppendAvccNalu(result.hvcc_payload, n.data, n.size);
        }
    }
    return result;
}

} // namespace gb28181
