#include "demux/h264_utils.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gb28181;

namespace {

bool BytesEqual(const uint8_t* data, size_t len, const std::vector<uint8_t>& expected) {
    return len == expected.size() && (len == 0 || std::memcmp(data, expected.data(), len) == 0);
}

// Spec C4: 4-NALU Annex-B (SPS / PPS / SEI / IDR) testing 4-byte before 3-byte start code matching
void TestSpecC4SplitAndIdrAvcc() {
    const std::vector<uint8_t> c4 = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,       // SPS (4B)
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80, 0xCC, 0xB2, // PPS (5B), followed by 3B start code
        0x00, 0x00, 0x01, 0x06, 0x05, 0xAA,                   // SEI (3B), followed by 4B start code
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84              // IDR (3B)
    };
    assert(c4.size() == 30);

    const auto nalus = SplitAnnexBNalus(c4.data(), c4.size());
    assert(nalus.size() == 4);

    assert(nalus[0].nal_type == 7);
    assert(BytesEqual(nalus[0].data, nalus[0].size, {0x67, 0x42, 0xC0, 0x1F}));

    assert(nalus[1].nal_type == 8);
    assert(BytesEqual(nalus[1].data, nalus[1].size, {0x68, 0xCB, 0x80, 0xCC, 0xB2}));

    // Must not leak a trailing 0x00 from the following 4-byte start code (00 00 00 01)
    assert(nalus[2].nal_type == 6);
    assert(BytesEqual(nalus[2].data, nalus[2].size, {0x06, 0x05, 0xAA}));

    assert(nalus[3].nal_type == 5);
    assert(BytesEqual(nalus[3].data, nalus[3].size, {0x65, 0x88, 0x84}));

    std::vector<uint8_t> idr_avcc;
    AppendAvccNalu(idr_avcc, nalus[3].data, nalus[3].size);
    const std::vector<uint8_t> expected_idr_avcc = {0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x84};
    assert(idr_avcc == expected_idr_avcc);
}

void TestAnnexBToAvccKeyframeAndStripMetadata() {
    // AUD + SPS + PPS + SEI + IDR
    const std::vector<uint8_t> frame = {
        0x00, 0x00, 0x00, 0x01, 0x09, 0xF0,                   // AUD (stripped)
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,       // SPS (extracted & stripped)
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80, 0xCC, 0xB2, // PPS (extracted & stripped)
        0x00, 0x00, 0x01, 0x06, 0x05, 0xAA,                   // SEI (kept in AVCC)
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84              // IDR (kept in AVCC, marks keyframe)
    };

    const H264AvccFrame out = AnnexBToAvcc(frame.data(), frame.size());
    assert(out.is_keyframe);
    assert((out.sps == std::vector<uint8_t>{0x67, 0x42, 0xC0, 0x1F}));
    assert((out.pps == std::vector<uint8_t>{0x68, 0xCB, 0x80, 0xCC, 0xB2}));

    const std::vector<uint8_t> expected_avcc = {
        0x00, 0x00, 0x00, 0x03, 0x06, 0x05, 0xAA,
        0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x84
    };
    assert(out.avcc_payload == expected_avcc);
}

void TestAnnexBToAvccNonKeyframe3ByteStartCodes() {
    const std::vector<uint8_t> p_frame = {
        0x00, 0x00, 0x01, 0x09, 0x30,       // AUD (stripped)
        0x00, 0x00, 0x01, 0x41, 0x9A, 0x24  // Non-IDR slice (type 1)
    };

    const H264AvccFrame out = AnnexBToAvcc(p_frame.data(), p_frame.size());
    assert(!out.is_keyframe);
    assert(out.sps.empty());
    assert(out.pps.empty());
    assert((out.avcc_payload == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x03, 0x41, 0x9A, 0x24}));
}

void TestDefensiveEdgeInputs() {
    assert(SplitAnnexBNalus(nullptr, 10).empty());
    const uint8_t tiny[3] = {0x00, 0x00, 0x01};
    assert(SplitAnnexBNalus(tiny, 0).empty());
    assert(SplitAnnexBNalus(tiny, 3).empty());

    const std::vector<uint8_t> bare_sc4 = {0x00, 0x00, 0x00, 0x01};
    assert(SplitAnnexBNalus(bare_sc4.data(), bare_sc4.size()).empty());

    const std::vector<uint8_t> no_sc = {0x11, 0x22, 0x33, 0x44, 0x55};
    assert(SplitAnnexBNalus(no_sc.data(), no_sc.size()).empty());

    // Consecutive start codes must not emit empty NALU
    const std::vector<uint8_t> back_to_back = {
        0x00, 0x00, 0x00, 0x01,
        0x00, 0x00, 0x01, 0x65, 0x88
    };
    const auto nalus = SplitAnnexBNalus(back_to_back.data(), back_to_back.size());
    assert(nalus.size() == 1);
    assert(nalus[0].nal_type == 5);
    assert(BytesEqual(nalus[0].data, nalus[0].size, {0x65, 0x88}));

    // AppendAvccNalu ignores null/empty inputs safely
    std::vector<uint8_t> avcc;
    AppendAvccNalu(avcc, nullptr, 5);
    AppendAvccNalu(avcc, tiny, 0);
    assert(avcc.empty());

    // 3-byte start code with 1-byte NALU at end (total 4 bytes)
    const std::vector<uint8_t> min_3b = {0x00, 0x00, 0x01, 0x65};
    const auto min_nalus = SplitAnnexBNalus(min_3b.data(), min_3b.size());
    assert(min_nalus.size() == 1);
    assert(min_nalus[0].nal_type == 5);
    assert(BytesEqual(min_nalus[0].data, min_nalus[0].size, {0x65}));

    // 5-byte zero-padded Annex-B start codes (00 00 00 00 01) must not leak trailing 0x00 onto SPS/PPS
    const std::vector<uint8_t> zero_padded = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1F,
        0x00, 0x00, 0x00, 0x00, 0x01, 0x68, 0xCB, 0x80,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x00, 0x00
    };
    const H264AvccFrame padded_out = AnnexBToAvcc(zero_padded.data(), zero_padded.size());
    assert(padded_out.is_keyframe);
    assert((padded_out.sps == std::vector<uint8_t>{0x67, 0x42, 0xC0, 0x1F}));
    assert((padded_out.pps == std::vector<uint8_t>{0x68, 0xCB, 0x80}));
    assert((padded_out.avcc_payload == std::vector<uint8_t>{0x00, 0x00, 0x00, 0x02, 0x65, 0x88}));
}

} // namespace

int main() {
    TestSpecC4SplitAndIdrAvcc();
    TestAnnexBToAvccKeyframeAndStripMetadata();
    TestAnnexBToAvccNonKeyframe3ByteStartCodes();
    TestDefensiveEdgeInputs();
    std::printf("test_h264_utils: ALL PASSED\n");
    return 0;
}
