#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gb28181 {

constexpr uint8_t kH264NalNonIdr = 1;
constexpr uint8_t kH264NalIdr    = 5;
constexpr uint8_t kH264NalSei    = 6;
constexpr uint8_t kH264NalSps    = 7;
constexpr uint8_t kH264NalPps    = 8;
constexpr uint8_t kH264NalAud    = 9;

struct H264NaluView {
    const uint8_t* data{nullptr};
    size_t size{0};
    uint8_t nal_type{0};
};

struct H264AvccFrame {
    bool is_keyframe{false};
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    std::vector<uint8_t> avcc_payload;
};

inline std::vector<H264NaluView> SplitAnnexBNalus(const uint8_t* data, size_t size) {
    std::vector<H264NaluView> nalus;
    if (!data || size < 4) {
        return nalus;
    }

    auto emit = [&](size_t start, size_t end) {
        // ITU-T H.264 Annex B §B.1.2: strip trailing_zero_8bits / zero_byte padding (e.g. 00 00 00 00 01)
        while (end > start && data[end - 1] == 0x00) {
            --end;
        }
        if (end > start) {
            nalus.push_back(H264NaluView{
                data + start,
                end - start,
                static_cast<uint8_t>(data[start] & 0x1F)
            });
        }
    };

    size_t i = 0;
    size_t nalu_start = size;

    while (i + 2 < size) {
        size_t sc_len = 0;
        // Match 4-byte start code before 3-byte to avoid leaking a trailing 0x00 onto the previous NALU
        if (i + 3 < size && data[i] == 0x00 && data[i + 1] == 0x00 &&
            data[i + 2] == 0x00 && data[i + 3] == 0x01) {
            sc_len = 4;
        } else if (data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x01) {
            sc_len = 3;
        }

        if (sc_len > 0) {
            if (nalu_start < i) {
                emit(nalu_start, i);
            }
            i += sc_len;
            nalu_start = i;
        } else {
            ++i;
        }
    }

    if (nalu_start < size) {
        emit(nalu_start, size);
    }

    return nalus;
}

inline void AppendAvccNalu(std::vector<uint8_t>& out, const uint8_t* nalu, size_t len) {
    if (!nalu || len == 0 || len > 0xFFFFFFFFu) {
        return;
    }
    const uint32_t sz = static_cast<uint32_t>(len);
    out.push_back(static_cast<uint8_t>((sz >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((sz >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((sz >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(sz & 0xFF));
    out.insert(out.end(), nalu, nalu + len);
}

inline H264AvccFrame AnnexBToAvcc(const uint8_t* data, size_t size) {
    H264AvccFrame result;
    const auto nalus = SplitAnnexBNalus(data, size);
    if (nalus.empty()) {
        return result;
    }

    result.avcc_payload.reserve(size);
    for (const auto& n : nalus) {
        if (n.nal_type == kH264NalSps) {
            result.sps.assign(n.data, n.data + n.size);
        } else if (n.nal_type == kH264NalPps) {
            result.pps.assign(n.data, n.data + n.size);
        } else if (n.nal_type == kH264NalAud) {
            continue;
        } else {
            if (n.nal_type == kH264NalIdr) {
                result.is_keyframe = true;
            }
            AppendAvccNalu(result.avcc_payload, n.data, n.size);
        }
    }
    return result;
}

} // namespace gb28181
