#include "demux/h265_utils.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gb28181;

namespace {

bool BytesEqual(const uint8_t* data, size_t len, const std::vector<uint8_t>& expected) {
    return len == expected.size() && (len == 0 || std::memcmp(data, expected.data(), len) == 0);
}

std::vector<std::vector<uint8_t>> UnpackLengthPrefixed(const std::vector<uint8_t>& payload) {
    std::vector<std::vector<uint8_t>> out;
    size_t off = 0;
    while (off + 4 <= payload.size()) {
        const uint32_t n = (static_cast<uint32_t>(payload[off]) << 24) |
                           (static_cast<uint32_t>(payload[off + 1]) << 16) |
                           (static_cast<uint32_t>(payload[off + 2]) << 8) |
                           static_cast<uint32_t>(payload[off + 3]);
        off += 4;
        assert(n > 0 && off + n <= payload.size());
        out.emplace_back(payload.begin() + static_cast<std::ptrdiff_t>(off),
                         payload.begin() + static_cast<std::ptrdiff_t>(off + n));
        off += n;
    }
    assert(off == payload.size());
    return out;
}

void TestNalHeaderPredicates() {
    // 2-byte HEVC NAL header: nal_unit_type = (b0 >> 1) & 0x3F
    assert(H265NalType(0x00) == kH265NalTrailN);    // 0
    assert(H265NalType(0x02) == kH265NalTrailR);    // 1
    assert(H265NalType(0x20) == kH265NalBlaWLp);    // 16
    assert(H265NalType(0x22) == 17);                // BLA_W_RADL
    assert(H265NalType(0x24) == 18);                // BLA_N_LP
    assert(H265NalType(0x26) == kH265NalIdrWRadl);  // 19
    assert(H265NalType(0x28) == kH265NalIdrNLp);    // 20
    assert(H265NalType(0x2A) == kH265NalCraNut);    // 21
    assert(H265NalType(0x40) == kH265NalVps);       // 32
    assert(H265NalType(0x42) == kH265NalSps);       // 33
    assert(H265NalType(0x44) == kH265NalPps);       // 34
    assert(H265NalType(0x46) == kH265NalAud);       // 35
    assert(H265NalType(0x4E) == kH265NalPrefixSei); // 39
    assert(H265NalType(0x50) == kH265NalSuffixSei); // 40

    assert(IsH265VclNal(0));
    assert(IsH265VclNal(1));
    assert(IsH265VclNal(19));
    assert(IsH265VclNal(31));
    assert(!IsH265VclNal(32));
    assert(!IsH265VclNal(39));

    for (uint8_t t = 16; t <= 21; ++t) {
        assert(IsH265IrapNal(t));
    }
    assert(!IsH265IrapNal(0));
    assert(!IsH265IrapNal(1));
    assert(!IsH265IrapNal(15));
    assert(!IsH265IrapNal(22));
    assert(!IsH265IrapNal(32));
    assert(!IsH265IrapNal(33));
    assert(!IsH265IrapNal(34));

    assert(IsH265AuPrefixNal(kH265NalVps));
    assert(IsH265AuPrefixNal(kH265NalSps));
    assert(IsH265AuPrefixNal(kH265NalPps));
    assert(IsH265AuPrefixNal(kH265NalAud));
    assert(IsH265AuPrefixNal(kH265NalPrefixSei));
    assert(!IsH265AuPrefixNal(kH265NalSuffixSei));
    assert(!IsH265AuPrefixNal(kH265NalTrailN));
    assert(!IsH265AuPrefixNal(kH265NalIdrWRadl));

    const uint8_t slice_first[4] = {0x26, 0x01, 0x80, 0xAA};
    const uint8_t slice_cont[4]  = {0x02, 0x01, 0x00, 0xBB};
    const uint8_t slice_short[2] = {0x26, 0x01};
    assert(IsH265FirstSlice(slice_first, sizeof(slice_first)));
    assert(!IsH265FirstSlice(slice_cont, sizeof(slice_cont)));
    assert(!IsH265FirstSlice(slice_short, sizeof(slice_short)));
    assert(!IsH265FirstSlice(nullptr, 4));
}

void TestAnnexBToHvccVpsSpsPpsAndIdr() {
    // Fixed Annex-B sample: AUD + VPS + SPS + PPS + PREFIX_SEI + IDR_W_RADL (mix of 4B & 3B start codes)
    const std::vector<uint8_t> frame = {
        0x00, 0x00, 0x00, 0x01, 0x46, 0x01, 0x50,                         // AUD (35, stripped)
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x80, // VPS (32)
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x80, // SPS (33)
        0x00, 0x00, 0x01,       0x44, 0x01, 0xC1, 0x72, 0xB4, 0x62, 0x40, // PPS (34, 3B SC)
        0x00, 0x00, 0x01,       0x4E, 0x01, 0x05, 0x02, 0xAA, 0xBB,       // PREFIX_SEI (39, kept)
        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0x80, 0x11, 0x22              // IDR_W_RADL (19, kept)
    };

    const auto nalus = SplitH265AnnexBNalus(frame.data(), frame.size());
    assert(nalus.size() == 6);
    assert(nalus[0].nal_type == kH265NalAud);
    assert(nalus[1].nal_type == kH265NalVps);
    assert(nalus[2].nal_type == kH265NalSps);
    assert(nalus[3].nal_type == kH265NalPps);
    assert(nalus[4].nal_type == kH265NalPrefixSei);
    assert(nalus[5].nal_type == kH265NalIdrWRadl);
    assert(BytesEqual(nalus[4].data, nalus[4].size, {0x4E, 0x01, 0x05, 0x02, 0xAA, 0xBB}));
    assert(BytesEqual(nalus[5].data, nalus[5].size, {0x26, 0x01, 0x80, 0x11, 0x22}));

    const H265HvccFrame out = AnnexBToHvcc(frame.data(), frame.size());
    assert(out.is_keyframe);
    assert((out.vps == std::vector<uint8_t>{0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x80}));
    assert((out.sps == std::vector<uint8_t>{0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x80}));
    assert((out.pps == std::vector<uint8_t>{0x44, 0x01, 0xC1, 0x72, 0xB4, 0x62, 0x40}));

    const auto unpacked = UnpackLengthPrefixed(out.hvcc_payload);
    assert(unpacked.size() == 2);
    assert((unpacked[0] == std::vector<uint8_t>{0x4E, 0x01, 0x05, 0x02, 0xAA, 0xBB}));
    assert((unpacked[1] == std::vector<uint8_t>{0x26, 0x01, 0x80, 0x11, 0x22}));
}

void TestAllIrapTypesAndTrailNMultiSlice() {
    // Every IRAP type 16..21 must be marked keyframe
    for (uint8_t t = 16; t <= 21; ++t) {
        const uint8_t b0 = static_cast<uint8_t>(t << 1);
        const std::vector<uint8_t> sample = {0x00, 0x00, 0x00, 0x01, b0, 0x01, 0x80, 0xCC};
        const H265HvccFrame out = AnnexBToHvcc(sample.data(), sample.size());
        assert(out.is_keyframe);
        const auto unpacked = UnpackLengthPrefixed(out.hvcc_payload);
        assert(unpacked.size() == 1);
        assert((unpacked[0] == std::vector<uint8_t>{b0, 0x01, 0x80, 0xCC}));
    }

    // TRAIL_N (type=0, must NOT be dropped!) + multi-slice continuation (type=1, first_slice=0)
    const std::vector<uint8_t> multi_slice = {
        0x00, 0x00, 0x01, 0x00, 0x01, 0x80, 0x11, 0x22, // TRAIL_N (0), first_slice=1
        0x00, 0x00, 0x01, 0x02, 0x01, 0x00, 0x33, 0x44  // TRAIL_R (1), first_slice=0
    };
    const auto nalus = SplitH265AnnexBNalus(multi_slice.data(), multi_slice.size());
    assert(nalus.size() == 2);
    assert(nalus[0].nal_type == kH265NalTrailN);
    assert(IsH265FirstSlice(nalus[0].data, nalus[0].size));
    assert(nalus[1].nal_type == kH265NalTrailR);
    assert(!IsH265FirstSlice(nalus[1].data, nalus[1].size));

    const H265HvccFrame out = AnnexBToHvcc(multi_slice.data(), multi_slice.size());
    assert(!out.is_keyframe);
    assert(out.vps.empty() && out.sps.empty() && out.pps.empty());
    const auto unpacked = UnpackLengthPrefixed(out.hvcc_payload);
    assert(unpacked.size() == 2);
    assert((unpacked[0] == std::vector<uint8_t>{0x00, 0x01, 0x80, 0x11, 0x22}));
    assert((unpacked[1] == std::vector<uint8_t>{0x02, 0x01, 0x00, 0x33, 0x44}));
}

void TestDefensiveEdgesAndZeroPadding() {
    assert(SplitH265AnnexBNalus(nullptr, 16).empty());
    const uint8_t tiny[4] = {0x00, 0x00, 0x00, 0x01};
    assert(SplitH265AnnexBNalus(tiny, 0).empty());
    assert(SplitH265AnnexBNalus(tiny, 4).empty());

    // 1-byte truncated HEVC NALU (< 2B header) must be discarded cleanly without OOB
    const std::vector<uint8_t> trunc_1b = {
        0x00, 0x00, 0x00, 0x01, 0x26,                   // 1B malformed NALU
        0x00, 0x00, 0x01, 0x2A, 0x01, 0x80, 0x77        // valid CRA_NUT
    };
    const auto nalus = SplitH265AnnexBNalus(trunc_1b.data(), trunc_1b.size());
    assert(nalus.size() == 1);
    assert(nalus[0].nal_type == kH265NalCraNut);
    assert(BytesEqual(nalus[0].data, nalus[0].size, {0x2A, 0x01, 0x80, 0x77}));

    // 5-byte zero-padded start codes + trailing 0x00 padding must not leak into VPS/SPS/PPS/payload
    const std::vector<uint8_t> padded = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x80,
        0x00, 0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x60, 0x80,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1, 0x40,
        0x00, 0x00, 0x00, 0x01, 0x28, 0x01, 0x80, 0x99, 0x00, 0x00
    };
    const H265HvccFrame out = AnnexBToHvcc(padded.data(), padded.size());
    assert(out.is_keyframe);
    assert((out.vps == std::vector<uint8_t>{0x40, 0x01, 0x0C, 0x80}));
    assert((out.sps == std::vector<uint8_t>{0x42, 0x01, 0x60, 0x80}));
    assert((out.pps == std::vector<uint8_t>{0x44, 0x01, 0xC1, 0x40}));
    const auto unpacked = UnpackLengthPrefixed(out.hvcc_payload);
    assert(unpacked.size() == 1);
    assert((unpacked[0] == std::vector<uint8_t>{0x28, 0x01, 0x80, 0x99}));
}

} // namespace

int main() {
    TestNalHeaderPredicates();
    TestAnnexBToHvccVpsSpsPpsAndIdr();
    TestAllIrapTypesAndTrailNMultiSlice();
    TestDefensiveEdgesAndZeroPadding();
    std::printf("test_h265_utils: ALL PASSED\n");
    return 0;
}
