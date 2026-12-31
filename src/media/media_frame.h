#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace gb28181 {

struct MediaFrame {
    bool is_keyframe{false};
    int64_t pts_ms{0};
    int64_t dts_ms{0};
    int64_t pts_90k{0};
    int64_t dts_90k{0};
    // AVCC format: SPS/PPS/AUD stripped, each NALU prefixed with 4-byte big-endian length.
    std::vector<uint8_t> avcc_payload;
};

using MediaFramePtr = std::shared_ptr<const MediaFrame>;

class MediaSink {
public:
    virtual ~MediaSink() = default;
    virtual void OnSequenceHeader(const std::vector<uint8_t>& sps,
                                  const std::vector<uint8_t>& pps) = 0;
    virtual void OnVideoFrame(const MediaFramePtr& frame) = 0;
    virtual void OnStreamReady() = 0;
    virtual void OnStreamError(int http_status, const char* reason) = 0;
};

} // namespace gb28181
