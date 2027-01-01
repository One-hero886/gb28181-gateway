#pragma once

#include "media/media_frame.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gb28181 {

inline constexpr size_t kMaxFlvAvcPayloadBytes = 0xFFFFFFu - 5u;

struct FlvTimestamps {
    uint32_t dts_ms{0};
    int32_t cts_ms{0};
};

// Per-sink monotonic FLV timestamp normalizer anchored at the sink's first video frame (0 ms).
class FlvTimestampNormalizer {
public:
    FlvTimestamps Normalize(int64_t pts_ms, int64_t dts_ms);
    uint32_t NormalizeAudio(int64_t pts_ms);
    uint32_t last_dts_ms() const { return last_dts_ms_; }
    bool has_base() const { return has_base_; }

private:
    bool has_base_{false};
    int64_t base_dts_ms_{0};
    uint32_t last_dts_ms_{0};
    uint32_t last_audio_dts_ms_{0};
};

// Returns the 13-byte FLV header + PreviousTagSize0 (0x01 video-only by default, 0x05 with audio).
std::vector<uint8_t> BuildFlvHeader(bool has_audio = false);

// Builds an FLV Audio Tag for G.711A (SoundFormat=7 -> 0x72) or G.711U (SoundFormat=8 -> 0x82).
// Layout: 11B Tag Header (TagType=8) + 1B SoundHeader + payload + 4B PrevTagSize.
std::vector<uint8_t> BuildG711AudioTag(AudioCodec codec,
                                       uint32_t dts_ms,
                                       const uint8_t* payload,
                                       size_t len);

// Builds an FLV Video Tag (11B header + AVCDecoderConfigurationRecord + 4B PrevTagSize).
// Returns empty vector if sps.size() < 4, pps.empty(), or length exceeds 16-bit limit.
std::vector<uint8_t> BuildAvcSequenceHeaderTag(const std::vector<uint8_t>& sps,
                                               const std::vector<uint8_t>& pps,
                                               uint32_t dts_ms = 0);

// Builds the 16-byte FLV Video Tag prefix (11B tag header + 5B AVC header) for zero-copy framing.
// Writes the 4-byte PrevTagSize into prev_tag_size_out (big-endian). Returns empty if payload invalid.
std::vector<uint8_t> BuildAvcVideoTagPrefix(bool is_keyframe,
                                            uint32_t dts_ms,
                                            int32_t cts_ms,
                                            size_t avcc_payload_len,
                                            uint8_t prev_tag_size_out[4]);

// Builds an FLV AVC NALU Video Tag (11B header + 5B AVC header + avcc_payload + 4B PrevTagSize).
// Returns empty vector if avcc_payload is empty or exceeds FLV 24-bit tag DataSize limit.
std::vector<uint8_t> BuildAvcVideoTag(bool is_keyframe,
                                      uint32_t dts_ms,
                                      int32_t cts_ms,
                                      const std::vector<uint8_t>& avcc_payload);

// Wraps payload in HTTP/1.1 Transfer-Encoding: chunked frame ("<hex>\r\n" + data + "\r\n").
// Returns empty vector when data is null or len == 0.
std::vector<uint8_t> WrapHttpChunk(const uint8_t* data, size_t len);
std::vector<uint8_t> WrapHttpChunk(const std::vector<uint8_t>& data);

} // namespace gb28181
