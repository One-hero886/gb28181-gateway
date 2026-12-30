#pragma once

#include <cstddef>
#include <cstdint>

namespace gb28181 {

struct RtpPacketView {
    uint8_t version{0};
    bool padding{false};
    bool extension{false};
    uint8_t csrc_count{0};
    bool marker{false};
    uint8_t payload_type{0};
    uint16_t seq{0};
    uint32_t timestamp{0};
    uint32_t ssrc{0};
    const uint8_t* payload{nullptr};
    size_t payload_len{0};
};

// 16-bit unsigned wrap-around delta mapped to [-32768, +32767]
inline int16_t SeqDiff(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(static_cast<uint16_t>(a - b));
}

inline bool SeqAfter(uint16_t a, uint16_t b) {
    return SeqDiff(a, b) > 0;
}

inline uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

inline bool ParseRtpPacket(const uint8_t* data, size_t len, RtpPacketView& out) {
    if (!data || len < 12) return false;

    const uint8_t b0 = data[0];
    const uint8_t b1 = data[1];

    out.version = (b0 >> 6) & 0x03;
    if (out.version != 2) return false;

    out.padding      = ((b0 >> 5) & 0x01) != 0;
    out.extension    = ((b0 >> 4) & 0x01) != 0;
    out.csrc_count   = b0 & 0x0F;
    out.marker       = ((b1 >> 7) & 0x01) != 0;
    out.payload_type = b1 & 0x7F;
    out.seq          = ReadBe16(data + 2);
    out.timestamp    = ReadBe32(data + 4);
    out.ssrc         = ReadBe32(data + 8);

    size_t offset = 12 + static_cast<size_t>(out.csrc_count) * 4;
    if (offset > len) return false;

    if (out.extension) {
        if (offset + 4 > len) return false;
        const uint16_t ext_words = ReadBe16(data + offset + 2);
        offset += 4 + static_cast<size_t>(ext_words) * 4;
        if (offset > len) return false;
    }

    size_t end = len;
    if (out.padding) {
        const uint8_t pad_len = data[len - 1];
        if (pad_len == 0 || offset + pad_len > len) return false;
        end -= pad_len;
    }

    out.payload = data + offset;
    out.payload_len = end - offset;
    return true;
}

} // namespace gb28181
