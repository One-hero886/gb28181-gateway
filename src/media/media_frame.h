#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace gb28181 {

enum class VideoCodec : uint8_t {
    Unknown = 0,
    H264 = 1,
    H265 = 2
};

enum class AudioCodec : uint8_t {
    None = 0,
    G711A = 1,
    G711U = 2
};

inline const char* VideoCodecName(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::H264:    return "h264";
        case VideoCodec::H265:    return "h265";
        case VideoCodec::Unknown: return "unknown";
    }
    return "unknown";
}

inline const char* AudioCodecName(AudioCodec codec) {
    switch (codec) {
        case AudioCodec::G711A: return "pcma";
        case AudioCodec::G711U: return "pcmu";
        case AudioCodec::None:  return "none";
    }
    return "none";
}

struct VideoConfig {
    VideoCodec video_codec{VideoCodec::Unknown};
    AudioCodec audio_codec{AudioCodec::None};
    std::vector<uint8_t> vps;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
};

struct MediaFrame {
    VideoCodec codec{VideoCodec::H264};
    bool is_keyframe{false};
    int64_t pts_ms{0};
    int64_t dts_ms{0};
    int64_t pts_90k{0};
    int64_t dts_90k{0};
    // 4-byte big-endian length-prefixed NALUs (AVCC for H.264 / HVCC-style for H.265; param sets & AUD stripped).
    std::vector<uint8_t> avcc_payload;
};

struct AudioFrame {
    AudioCodec codec{AudioCodec::None};
    uint32_t sample_rate{8000};
    uint8_t channels{1};
    int64_t pts_ms{0};
    int64_t pts_90k{0};
    std::vector<uint8_t> payload;
};

using MediaFramePtr = std::shared_ptr<const MediaFrame>;
using AudioFramePtr = std::shared_ptr<const AudioFrame>;

class MediaSink {
public:
    virtual ~MediaSink() = default;
    virtual void OnSequenceHeader(const std::vector<uint8_t>& sps,
                                  const std::vector<uint8_t>& pps) = 0;
    virtual void OnVideoConfig(const VideoConfig& cfg) {
        if (cfg.video_codec == VideoCodec::H264) {
            OnSequenceHeader(cfg.sps, cfg.pps);
        }
    }
    virtual void OnVideoFrame(const MediaFramePtr& frame) = 0;
    virtual void OnAudioFrame(const AudioFramePtr& /*frame*/) {}
    virtual void OnStreamReady() = 0;
    virtual void OnStreamError(int http_status, const char* reason) = 0;
};

} // namespace gb28181
