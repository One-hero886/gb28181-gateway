#include "media/media_source.h"

#include "demux/h264_utils.h"

#include <algorithm>
#include <utility>

namespace gb28181 {
namespace {

struct DestroyGuard {
    bool** slot;
    bool* prev;
    bool destroyed{false};

    explicit DestroyGuard(bool*& flag_slot) : slot(&flag_slot), prev(flag_slot) {
        *slot = &destroyed;
    }
    ~DestroyGuard() {
        if (destroyed) {
            if (prev != nullptr) {
                *prev = true;
            }
        } else {
            *slot = prev;
        }
    }
};

} // namespace

MediaSource::MediaSource(size_t max_gop_bytes, ReadyCallback on_ready)
    : max_gop_bytes_(max_gop_bytes), on_ready_(std::move(on_ready)) {}

MediaSource::~MediaSource() {
    if (destroyed_flag_ != nullptr) {
        *destroyed_flag_ = true;
    }
}

bool MediaSource::IsSinkRegistered(const MediaSink* sink) const {
    return std::any_of(sinks_.begin(), sinks_.end(),
                       [sink](const SinkEntry& e) { return e.sink == sink; });
}

void MediaSource::ClearGopCache() {
    gop_frames_.clear();
    gop_bytes_ = 0;
    gop_capped_ = false;
}

void MediaSource::CacheGopFrame(const MediaFramePtr& frame) {
    const size_t fbytes = frame->avcc_payload.size();
    if (frame->is_keyframe) {
        ClearGopCache();
        if (fbytes <= max_gop_bytes_ && kMaxGopFrames > 0) {
            gop_frames_.push_back(frame);
            gop_bytes_ = fbytes;
        } else {
            gop_capped_ = true;
            ++gop_truncated_frames_;
        }
        return;
    }

    if (gop_capped_ || gop_frames_.empty()) {
        ++gop_truncated_frames_;
        return;
    }

    if (gop_frames_.size() < kMaxGopFrames && fbytes <= max_gop_bytes_ - gop_bytes_) {
        gop_frames_.push_back(frame);
        gop_bytes_ += fbytes;
    } else {
        gop_capped_ = true;
        ++gop_truncated_frames_;
    }
}

void MediaSource::AddSink(MediaSink* sink) {
    if (sink == nullptr || IsSinkRegistered(sink)) {
        return;
    }
    const bool wait_idr = ready_ && gop_frames_.empty();
    sinks_.push_back(SinkEntry{sink, wait_idr});
    ++sinks_version_;

    if (!ready_) {
        return;
    }

    DestroyGuard guard(destroyed_flag_);
    const auto sps_copy = sps_;
    const auto pps_copy = pps_;
    const auto gop_copy = gop_frames_;

    const uint64_t initial_ver = sinks_version_;
    sink->OnStreamReady();
    if (guard.destroyed) return;
    if (sinks_version_ != initial_ver && !IsSinkRegistered(sink)) return;

    sink->OnSequenceHeader(sps_copy, pps_copy);
    if (guard.destroyed) return;

    for (const auto& f : gop_copy) {
        if (sinks_version_ != initial_ver && !IsSinkRegistered(sink)) break;
        sink->OnVideoFrame(f);
        if (guard.destroyed) return;
    }
}

void MediaSource::RemoveSink(MediaSink* sink) {
    auto it = std::find_if(sinks_.begin(), sinks_.end(),
                           [sink](const SinkEntry& e) { return e.sink == sink; });
    if (it != sinks_.end()) {
        sinks_.erase(it);
        ++sinks_version_;
    }
}

void MediaSource::PushAnnexBFrame(int64_t pts_ms,
                                  int64_t dts_ms,
                                  const uint8_t* data,
                                  size_t len,
                                  std::optional<int64_t> pts_90k,
                                  std::optional<int64_t> dts_90k) {
    if (data == nullptr || len == 0) {
        return;
    }

    H264AvccFrame avcc = AnnexBToAvcc(data, len);
    bool seq_changed = false;
    if (!avcc.sps.empty() && avcc.sps != sps_) {
        sps_ = std::move(avcc.sps);
        seq_changed = true;
    }
    if (!avcc.pps.empty() && avcc.pps != pps_) {
        pps_ = std::move(avcc.pps);
        seq_changed = true;
    }

    const bool has_seq = !sps_.empty() && !pps_.empty();
    DestroyGuard guard(destroyed_flag_);

    if (ready_ && seq_changed && has_seq) {
        // Parameter set changed mid-stream: discard old-parameter GOP and notify active sinks.
        ClearGopCache();
        const auto snapshot = sinks_;
        const auto sps_copy = sps_;
        const auto pps_copy = pps_;
        const uint64_t initial_ver = sinks_version_;
        for (const auto& entry : snapshot) {
            if (sinks_version_ != initial_ver && !IsSinkRegistered(entry.sink)) continue;
            entry.sink->OnSequenceHeader(sps_copy, pps_copy);
            if (guard.destroyed) return;
        }
    }

    if (avcc.avcc_payload.empty()) {
        return;
    }

    const bool becoming_ready = !ready_;
    if (becoming_ready && (!avcc.is_keyframe || !has_seq)) {
        ++dropped_pre_idr_frames_;
        return;
    }

    auto frame = std::make_shared<MediaFrame>();
    frame->is_keyframe = avcc.is_keyframe;
    frame->pts_ms = pts_ms;
    frame->dts_ms = dts_ms;
    frame->pts_90k = pts_90k.value_or(pts_ms * 90);
    frame->dts_90k = dts_90k.value_or(dts_ms * 90);
    frame->avcc_payload = std::move(avcc.avcc_payload);

    ++total_frames_;
    CacheGopFrame(frame);

    if (becoming_ready) {
        ready_ = true;
        // Notify owner (e.g. StreamSession Inviting -> Streaming) BEFORE fan-out so re-entrant Unsubscribe sees Streaming.
        if (on_ready_) {
            ReadyCallback cb = on_ready_;
            cb();
            if (guard.destroyed) return;
        }

        const auto snapshot = sinks_;
        const auto sps_copy = sps_;
        const auto pps_copy = pps_;
        const uint64_t initial_ver = sinks_version_;
        for (const auto& entry : snapshot) {
            if (sinks_version_ != initial_ver && !IsSinkRegistered(entry.sink)) continue;
            entry.sink->OnStreamReady();
            if (guard.destroyed) return;
            if (sinks_version_ != initial_ver && !IsSinkRegistered(entry.sink)) continue;
            entry.sink->OnSequenceHeader(sps_copy, pps_copy);
            if (guard.destroyed) return;
            if (sinks_version_ != initial_ver && !IsSinkRegistered(entry.sink)) continue;
            entry.sink->OnVideoFrame(frame);
            if (guard.destroyed) return;
        }
        return;
    }

    if (frame->is_keyframe) {
        for (auto& entry : sinks_) {
            entry.waiting_for_idr = false;
        }
    }

    const auto snapshot = sinks_;
    const uint64_t initial_ver = sinks_version_;
    for (const auto& entry : snapshot) {
        if (!frame->is_keyframe && entry.waiting_for_idr) {
            continue;
        }
        if (sinks_version_ != initial_ver && !IsSinkRegistered(entry.sink)) continue;
        entry.sink->OnVideoFrame(frame);
        if (guard.destroyed) return;
    }
}

void MediaSource::NotifyError(int http_status, const char* reason) {
    DestroyGuard guard(destroyed_flag_);

    const auto snapshot = sinks_;
    for (const auto& entry : snapshot) {
        if (!IsSinkRegistered(entry.sink)) {
            continue;
        }
        RemoveSink(entry.sink);
        entry.sink->OnStreamError(http_status, reason);
        if (guard.destroyed) return;
    }
}

} // namespace gb28181
