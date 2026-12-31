#pragma once

#include "media/media_frame.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace gb28181 {

class MediaSource {
public:
    // Kept at 2MB so mid-stream 1-GOP fast-start replay always fits under default 4MB slow-client cap.
    static constexpr size_t kDefaultMaxGopBytes = 2 * 1024 * 1024;
    static constexpr size_t kMaxGopFrames = 600;
    using ReadyCallback = std::function<void()>;

    explicit MediaSource(size_t max_gop_bytes = kDefaultMaxGopBytes,
                         ReadyCallback on_ready = nullptr);
    ~MediaSource();

    MediaSource(const MediaSource&) = delete;
    MediaSource& operator=(const MediaSource&) = delete;
    MediaSource(MediaSource&&) = delete;
    MediaSource& operator=(MediaSource&&) = delete;

    // If ready, replays OnStreamReady -> OnSequenceHeader -> cached 1 GOP to sink immediately.
    void AddSink(MediaSink* sink);
    void RemoveSink(MediaSink* sink);

    // Converts Annex-B AU to immutable AVCC MediaFrame, updates SPS/PPS & bounded GOP, fans out.
    void PushAnnexBFrame(int64_t pts_ms,
                         int64_t dts_ms,
                         const uint8_t* data,
                         size_t len,
                         std::optional<int64_t> pts_90k = std::nullopt,
                         std::optional<int64_t> dts_90k = std::nullopt);

    // Notifies all registered sinks and clears sink list safely (re-entrancy safe).
    void NotifyError(int http_status, const char* reason);

    bool is_ready() const { return ready_; }
    size_t sink_count() const { return sinks_.size(); }
    size_t gop_frame_count() const { return gop_frames_.size(); }
    size_t gop_cached_bytes() const { return gop_bytes_; }
    uint64_t dropped_pre_idr_frames() const { return dropped_pre_idr_frames_; }
    uint64_t gop_truncated_frames() const { return gop_truncated_frames_; }
    uint64_t total_frames() const { return total_frames_; }
    const std::vector<uint8_t>& sps() const { return sps_; }
    const std::vector<uint8_t>& pps() const { return pps_; }

private:
    struct SinkEntry {
        MediaSink* sink{nullptr};
        bool waiting_for_idr{false};
    };

    bool IsSinkRegistered(const MediaSink* sink) const;
    void CacheGopFrame(const MediaFramePtr& frame);
    void ClearGopCache();

    size_t max_gop_bytes_{kDefaultMaxGopBytes};
    ReadyCallback on_ready_;
    bool ready_{false};
    bool gop_capped_{false};
    std::vector<uint8_t> sps_;
    std::vector<uint8_t> pps_;
    std::vector<MediaFramePtr> gop_frames_;
    size_t gop_bytes_{0};
    std::vector<SinkEntry> sinks_;
    uint64_t sinks_version_{0};
    uint64_t dropped_pre_idr_frames_{0};
    uint64_t gop_truncated_frames_{0};
    uint64_t total_frames_{0};
    bool* destroyed_flag_{nullptr};
};

} // namespace gb28181
