#include "http_flv/flv_muxer.h"

#include <algorithm>
#include <cstdio>
#include <limits>

namespace gb28181 {

namespace {

constexpr size_t kFlvTagHeaderSize = 11;
constexpr size_t kMaxFlvDataSize = 0xFFFFFFu;
constexpr int64_t kMinCtsMs = -0x800000;
constexpr int64_t kMaxCtsMs = 0x7FFFFF;

void AppendBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void AppendBe24(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void WriteBe32(uint8_t dst[4], uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
    uint8_t b[4];
    WriteBe32(b, v);
    out.insert(out.end(), b, b + 4);
}

void AppendTagHeader(std::vector<uint8_t>& out, uint8_t tag_type, uint32_t data_size, uint32_t dts_ms) {
    out.push_back(tag_type);
    AppendBe24(out, data_size);
    AppendBe24(out, dts_ms & 0xFFFFFFu);
    out.push_back(static_cast<uint8_t>((dts_ms >> 24) & 0xFFu)); // TimestampExtended
    out.push_back(0x00u); // StreamID[0..2] = 0
    out.push_back(0x00u);
    out.push_back(0x00u);
}

void AppendVideoTagHeader(std::vector<uint8_t>& out, uint32_t data_size, uint32_t dts_ms) {
    AppendTagHeader(out, 0x09u, data_size, dts_ms);
}

int32_t ClampCts(int64_t raw_cts) {
    return static_cast<int32_t>(std::clamp<int64_t>(raw_cts, kMinCtsMs, kMaxCtsMs));
}

} // namespace

FlvTimestamps FlvTimestampNormalizer::Normalize(int64_t pts_ms, int64_t dts_ms) {
    if (!has_base_) {
        has_base_ = true;
        base_dts_ms_ = dts_ms;
        last_dts_ms_ = 0;
    } else if (dts_ms > base_dts_ms_) {
        const uint64_t delta = static_cast<uint64_t>(dts_ms - base_dts_ms_);
        const uint32_t candidate = static_cast<uint32_t>(
            std::min<uint64_t>(delta, std::numeric_limits<uint32_t>::max()));
        if (candidate > last_dts_ms_) {
            last_dts_ms_ = candidate;
        }
    }

    FlvTimestamps ts;
    ts.dts_ms = last_dts_ms_;
    ts.cts_ms = ClampCts(pts_ms - dts_ms);
    return ts;
}

uint32_t FlvTimestampNormalizer::NormalizeAudio(int64_t pts_ms) {
    if (!has_base_) {
        return 0u;
    }
    if (pts_ms > base_dts_ms_) {
        const uint64_t delta = static_cast<uint64_t>(pts_ms - base_dts_ms_);
        const uint32_t candidate = static_cast<uint32_t>(
            std::min<uint64_t>(delta, std::numeric_limits<uint32_t>::max()));
        if (candidate > last_audio_dts_ms_) {
            last_audio_dts_ms_ = candidate;
        }
    }
    return last_audio_dts_ms_;
}

std::vector<uint8_t> BuildFlvHeader(bool has_audio) {
    return {
        0x46u, 0x4Cu, 0x56u, // "FLV"
        0x01u,               // Version 1
        static_cast<uint8_t>(has_audio ? 0x05u : 0x01u), // Flags: video(+audio)
        0x00u, 0x00u, 0x00u, 0x09u, // DataOffset = 9
        0x00u, 0x00u, 0x00u, 0x00u  // PreviousTagSize0 = 0
    };
}

std::vector<uint8_t> BuildG711AudioTag(AudioCodec codec,
                                       uint32_t dts_ms,
                                       const uint8_t* payload,
                                       size_t len) {
    if (payload == nullptr || len == 0 || len > kMaxFlvDataSize - 1u) {
        return {};
    }
    uint8_t sound_hdr = 0;
    if (codec == AudioCodec::G711A) {
        sound_hdr = 0x72u; // SoundFormat=7 (G.711 A-law), Rate=0, Size=1 (16-bit), Type=0 (mono)
    } else if (codec == AudioCodec::G711U) {
        sound_hdr = 0x82u; // SoundFormat=8 (G.711 mu-law), Rate=0, Size=1 (16-bit), Type=0 (mono)
    } else {
        return {};
    }

    const size_t data_size = 1u + len;
    std::vector<uint8_t> out;
    out.reserve(kFlvTagHeaderSize + data_size + 4u);
    AppendTagHeader(out, 0x08u, static_cast<uint32_t>(data_size), dts_ms);
    out.push_back(sound_hdr);
    out.insert(out.end(), payload, payload + len);
    AppendBe32(out, static_cast<uint32_t>(kFlvTagHeaderSize + data_size));
    return out;
}

std::vector<uint8_t> BuildAvcSequenceHeaderTag(const std::vector<uint8_t>& sps,
                                               const std::vector<uint8_t>& pps,
                                               uint32_t dts_ms) {
    if (sps.size() < 4 || pps.empty() || sps.size() > 0xFFFFu || pps.size() > 0xFFFFu) {
        return {};
    }

    // 5B VideoTagHeader + 6B AVCC config + 2B spsLen + sps + 1B numPps + 2B ppsLen + pps
    const size_t data_size = 5u + 6u + 2u + sps.size() + 1u + 2u + pps.size();
    if (data_size > kMaxFlvDataSize) {
        return {};
    }

    std::vector<uint8_t> out;
    out.reserve(kFlvTagHeaderSize + data_size + 4u);

    AppendVideoTagHeader(out, static_cast<uint32_t>(data_size), dts_ms);

    out.push_back(0x17u); // Keyframe (1) + AVC (7)
    out.push_back(0x00u); // AVCPacketType = Sequence Header
    AppendBe24(out, 0u);  // CompositionTime = 0

    // AVCDecoderConfigurationRecord (ISO/IEC 14496-15)
    out.push_back(0x01u); // configurationVersion
    out.push_back(sps[1]); // AVCProfileIndication
    out.push_back(sps[2]); // profile_compatibility
    out.push_back(sps[3]); // AVCLevelIndication
    out.push_back(0xFFu); // lengthSizeMinusOne = 3 (4-byte NALU lengths)
    out.push_back(0xE1u); // numOfSequenceParameterSets = 1
    AppendBe16(out, static_cast<uint16_t>(sps.size()));
    out.insert(out.end(), sps.begin(), sps.end());
    out.push_back(0x01u); // numOfPictureParameterSets = 1
    AppendBe16(out, static_cast<uint16_t>(pps.size()));
    out.insert(out.end(), pps.begin(), pps.end());

    AppendBe32(out, static_cast<uint32_t>(kFlvTagHeaderSize + data_size));
    return out;
}

std::vector<uint8_t> BuildAvcVideoTagPrefix(bool is_keyframe,
                                            uint32_t dts_ms,
                                            int32_t cts_ms,
                                            size_t avcc_payload_len,
                                            uint8_t prev_tag_size_out[4]) {
    if (avcc_payload_len == 0 || avcc_payload_len > kMaxFlvAvcPayloadBytes) {
        return {};
    }

    const size_t data_size = 5u + avcc_payload_len;
    std::vector<uint8_t> out;
    out.reserve(kFlvTagHeaderSize + 5u);

    AppendVideoTagHeader(out, static_cast<uint32_t>(data_size), dts_ms);
    out.push_back(is_keyframe ? 0x17u : 0x27u); // Keyframe=1 / Inter=2, CodecID=7 (AVC)
    out.push_back(0x01u);                       // AVCPacketType = AVC NALU
    const int32_t clamped_cts = ClampCts(cts_ms);
    AppendBe24(out, static_cast<uint32_t>(clamped_cts) & 0xFFFFFFu);

    WriteBe32(prev_tag_size_out, static_cast<uint32_t>(kFlvTagHeaderSize + data_size));
    return out;
}

std::vector<uint8_t> BuildAvcVideoTag(bool is_keyframe,
                                      uint32_t dts_ms,
                                      int32_t cts_ms,
                                      const std::vector<uint8_t>& avcc_payload) {
    uint8_t prev_size[4];
    auto prefix = BuildAvcVideoTagPrefix(is_keyframe, dts_ms, cts_ms, avcc_payload.size(), prev_size);
    if (prefix.empty()) {
        return {};
    }

    std::vector<uint8_t> out;
    out.reserve(prefix.size() + avcc_payload.size() + 4u);
    out.insert(out.end(), prefix.begin(), prefix.end());
    out.insert(out.end(), avcc_payload.begin(), avcc_payload.end());
    out.insert(out.end(), prev_size, prev_size + 4u);
    return out;
}

std::vector<uint8_t> WrapHttpChunk(const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) {
        return {};
    }

    char prefix[32];
    const int prefix_len = std::snprintf(prefix, sizeof(prefix), "%zx\r\n", len);
    if (prefix_len <= 0) {
        return {};
    }

    std::vector<uint8_t> out;
    out.reserve(static_cast<size_t>(prefix_len) + len + 2u);
    out.insert(out.end(), prefix, prefix + prefix_len);
    out.insert(out.end(), data, data + len);
    out.push_back(static_cast<uint8_t>('\r'));
    out.push_back(static_cast<uint8_t>('\n'));
    return out;
}

std::vector<uint8_t> WrapHttpChunk(const std::vector<uint8_t>& data) {
    return WrapHttpChunk(data.data(), data.size());
}

} // namespace gb28181
