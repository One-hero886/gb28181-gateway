#include "common/md5.h"

#include <array>
#include <cstring>

namespace gb28181 {
namespace {

constexpr std::array<uint32_t, 64> kShift = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

constexpr std::array<uint32_t, 64> kSine = {
    0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU,
    0xf57c0fafU, 0x4787c62aU, 0xa8304613U, 0xfd469501U,
    0x698098d8U, 0x8b44f7afU, 0xffff5bb1U, 0x895cd7beU,
    0x6b901122U, 0xfd987193U, 0xa679438eU, 0x49b40821U,
    0xf61e2562U, 0xc040b340U, 0x265e5a51U, 0xe9b6c7aaU,
    0xd62f105dU, 0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U,
    0x21e1cde6U, 0xc33707d6U, 0xf4d50d87U, 0x455a14edU,
    0xa9e3e905U, 0xfcefa3f8U, 0x676f02d9U, 0x8d2a4c8aU,
    0xfffa3942U, 0x8771f681U, 0x6d9d6122U, 0xfde5380cU,
    0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U,
    0x289b7ec6U, 0xeaa127faU, 0xd4ef3085U, 0x04881d05U,
    0xd9d4d039U, 0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U,
    0xf4292244U, 0x432aff97U, 0xab9423a7U, 0xfc93a039U,
    0x655b59c3U, 0x8f0ccc92U, 0xffeff47dU, 0x85845dd1U,
    0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U,
    0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU, 0xeb86d391U,
};

inline uint32_t RotateLeft(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32U - n));
}

inline uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) |
           (static_cast<uint32_t>(p[3]) << 24U);
}

void ProcessBlock(const uint8_t block[64], uint32_t state[4]) {
    uint32_t m[16];
    for (size_t i = 0; i < 16; ++i) {
        m[i] = ReadLe32(block + i * 4);
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];

    for (uint32_t i = 0; i < 64; ++i) {
        uint32_t f = 0;
        uint32_t g = 0;
        if (i < 16) {
            f = (b & c) | ((~b) & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | ((~d) & c);
            g = (5U * i + 1U) % 16U;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3U * i + 5U) % 16U;
        } else {
            f = c ^ (b | (~d));
            g = (7U * i) % 16U;
        }

        const uint32_t next_d = d;
        d = c;
        c = b;
        b = b + RotateLeft(a + f + kSine[i] + m[g], kShift[i]);
        a = next_d;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

} // namespace

std::string Md5Hex(const uint8_t* data, size_t len) {
    uint32_t state[4] = {0x67452301U, 0xefcdab89U, 0x98badcfeU, 0x10325476U};

    size_t offset = 0;
    while (offset + 64 <= len) {
        ProcessBlock(data + offset, state);
        offset += 64;
    }

    uint8_t tail[128];
    std::memset(tail, 0, sizeof(tail));
    const size_t rem = len - offset;
    if (rem > 0 && data != nullptr) {
        std::memcpy(tail, data + offset, rem);
    }
    tail[rem] = 0x80U;

    const size_t padded_len = (rem < 56) ? 64 : 128;
    const uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
    for (size_t i = 0; i < 8; ++i) {
        tail[padded_len - 8 + i] = static_cast<uint8_t>((bit_len >> (i * 8U)) & 0xFFU);
    }

    ProcessBlock(tail, state);
    if (padded_len == 128) {
        ProcessBlock(tail + 64, state);
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(32, '0');
    for (size_t i = 0; i < 4; ++i) {
        for (size_t b = 0; b < 4; ++b) {
            const uint8_t byte = static_cast<uint8_t>((state[i] >> (b * 8U)) & 0xFFU);
            const size_t idx = (i * 4 + b) * 2;
            out[idx] = kHex[byte >> 4U];
            out[idx + 1] = kHex[byte & 0x0FU];
        }
    }
    return out;
}

std::string Md5Hex(std::string_view input) {
    return Md5Hex(reinterpret_cast<const uint8_t*>(input.data()), input.size());
}

} // namespace gb28181
