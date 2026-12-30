#include "rtp/rtp_packet.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <vector>

using gb28181::ParseRtpPacket;
using gb28181::RtpPacketView;
using gb28181::SeqAfter;
using gb28181::SeqDiff;

int main() {
    // 1. 16-bit sequence wrap-around arithmetic
    assert(SeqDiff(0, 65535) == 1);
    assert(SeqDiff(2, 65534) == 4);
    assert(SeqDiff(65534, 2) == -4);
    assert(SeqDiff(100, 100) == 0);
    assert(SeqAfter(0, 65535));
    assert(SeqAfter(2, 65534));
    assert(!SeqAfter(65534, 2));
    assert(!SeqAfter(100, 100));

    // 2. Fixture B1: 30-byte RFC 3550 packet (12B hdr + 4B CSRC + 8B Ext + 4B payload + 2B Pad)
    const std::vector<uint8_t> b1 = {
        0xB1, 0xE0, 0xFF, 0xFE,
        0x00, 0x00, 0xAF, 0xC8,
        0x05, 0xF5, 0xE1, 0x01,
        0x11, 0x22, 0x33, 0x44,
        0xBE, 0xDE, 0x00, 0x01,
        0xAA, 0xBB, 0xCC, 0xDD,
        0xDE, 0xAD, 0xBE, 0xEF,
        0x00, 0x02
    };
    assert(b1.size() == 30);
    RtpPacketView v{};
    assert(ParseRtpPacket(b1.data(), b1.size(), v));
    assert(v.version == 2);
    assert(v.padding);
    assert(v.extension);
    assert(v.csrc_count == 1);
    assert(v.marker);
    assert(v.payload_type == 96);
    assert(v.seq == 65534);
    assert(v.timestamp == 45000);
    assert(v.ssrc == 0x05F5E101u);
    assert(v.payload_len == 4);
    assert(v.payload[0] == 0xDE && v.payload[1] == 0xAD &&
           v.payload[2] == 0xBE && v.payload[3] == 0xEF);

    // 3. Fixture B2: malformed / truncated packets must return false without OOB reads
    const std::vector<uint8_t> too_short(11, 0x80);
    assert(!ParseRtpPacket(too_short.data(), too_short.size(), v));
    assert(!ParseRtpPacket(nullptr, 12, v));

    std::vector<uint8_t> bad_ver(12, 0x00);
    bad_ver[0] = 0x40; // V=1
    assert(!ParseRtpPacket(bad_ver.data(), bad_ver.size(), v));

    std::vector<uint8_t> trunc_cc(16, 0x00);
    trunc_cc[0] = 0x82; // V=2, CC=2 -> needs 20 bytes
    assert(!ParseRtpPacket(trunc_cc.data(), trunc_cc.size(), v));

    std::vector<uint8_t> trunc_ext_hdr(14, 0x00);
    trunc_ext_hdr[0] = 0x90; // V=2, X=1 -> needs >= 16 bytes for extension header
    assert(!ParseRtpPacket(trunc_ext_hdr.data(), trunc_ext_hdr.size(), v));

    std::vector<uint8_t> trunc_ext_body(16, 0x00);
    trunc_ext_body[0] = 0x90; // V=2, X=1
    trunc_ext_body[14] = 0x00;
    trunc_ext_body[15] = 0x02; // ext_words=2 -> needs 16 + 8 = 24 bytes
    assert(!ParseRtpPacket(trunc_ext_body.data(), trunc_ext_body.size(), v));

    std::vector<uint8_t> bad_pad_zero(14, 0x00);
    bad_pad_zero[0] = 0xA0; // V=2, P=1, pad_len=0 (invalid)
    assert(!ParseRtpPacket(bad_pad_zero.data(), bad_pad_zero.size(), v));

    std::vector<uint8_t> bad_pad_big(14, 0x00);
    bad_pad_big[0] = 0xA0; // V=2, P=1, pad_len=0xFF > remaining 2B
    bad_pad_big[13] = 0xFF;
    assert(!ParseRtpPacket(bad_pad_big.data(), bad_pad_big.size(), v));

    std::cout << "test_rtp_packet PASSED\n";
    return 0;
}
