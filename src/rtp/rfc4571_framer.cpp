#include "rtp/rfc4571_framer.h"

#include <cstring>

namespace gb28181 {

Rfc4571Framer::Rfc4571Framer(size_t max_buffer_bytes)
    : max_buffer_bytes_(max_buffer_bytes) {}

Rfc4571Status Rfc4571Framer::Feed(const uint8_t* data,
                                  size_t len,
                                  const FrameCallback& on_frame,
                                  size_t max_frames) {
    if (len > 0) {
        if (!data || len > max_buffer_bytes_ - buffered_bytes()) {
            return Rfc4571Status::BufferOverflow;
        }
        CompactIfNeeded(len);
        buf_.insert(buf_.end(), data, data + len);
    } else {
        CompactIfNeeded(0);
    }

    return Drain(on_frame, max_frames);
}

Rfc4571Status Rfc4571Framer::Drain(const FrameCallback& on_frame, size_t max_frames) {
    size_t delivered = 0;
    while (delivered < max_frames) {
        const size_t avail = buffered_bytes();
        if (avail < 2) {
            break;
        }
        const uint16_t frame_len = static_cast<uint16_t>(
            (static_cast<uint16_t>(buf_[read_offset_]) << 8) | buf_[read_offset_ + 1]);
        if (frame_len < kMinRtpFrameBytes) {
            return Rfc4571Status::FrameTooShort;
        }
        if (static_cast<size_t>(frame_len) + 2u > max_buffer_bytes_) {
            return Rfc4571Status::BufferOverflow;
        }
        if (avail < static_cast<size_t>(frame_len) + 2u) {
            break;
        }

        const uint8_t* frame_ptr = buf_.data() + read_offset_ + 2u;
        read_offset_ += static_cast<size_t>(frame_len) + 2u;
        ++delivered;
        if (on_frame) {
            on_frame(frame_ptr, frame_len);
        }
    }

    CompactIfNeeded(0);

    return has_pending_drain() ? Rfc4571Status::Ok : Rfc4571Status::NeedMoreData;
}

void Rfc4571Framer::Reset() {
    buf_.clear();
    read_offset_ = 0;
}

bool Rfc4571Framer::has_complete_frame() const {
    const size_t avail = buffered_bytes();
    if (avail < 2) {
        return false;
    }
    const uint16_t frame_len = static_cast<uint16_t>(
        (static_cast<uint16_t>(buf_[read_offset_]) << 8) | buf_[read_offset_ + 1]);
    return frame_len >= kMinRtpFrameBytes && avail >= static_cast<size_t>(frame_len) + 2u;
}

bool Rfc4571Framer::has_pending_drain() const {
    const size_t avail = buffered_bytes();
    if (avail < 2) {
        return false;
    }
    const uint16_t frame_len = static_cast<uint16_t>(
        (static_cast<uint16_t>(buf_[read_offset_]) << 8) | buf_[read_offset_ + 1]);
    return frame_len < kMinRtpFrameBytes ||
           static_cast<size_t>(frame_len) + 2u > max_buffer_bytes_ ||
           avail >= static_cast<size_t>(frame_len) + 2u;
}

void Rfc4571Framer::CompactIfNeeded(size_t incoming_len) {
    if (read_offset_ == 0) {
        return;
    }
    if (read_offset_ == buf_.size()) {
        buf_.clear();
        read_offset_ = 0;
    } else if (read_offset_ >= 65536 || incoming_len > max_buffer_bytes_ - buf_.size()) {
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(read_offset_));
        read_offset_ = 0;
    }
}

std::vector<uint8_t> BuildRfc4571Frame(const uint8_t* rtp_data, size_t rtp_len) {
    if (!rtp_data || rtp_len == 0 || rtp_len > 0xFFFFu) {
        return {};
    }
    std::vector<uint8_t> out(2u + rtp_len);
    out[0] = static_cast<uint8_t>((rtp_len >> 8) & 0xFFu);
    out[1] = static_cast<uint8_t>(rtp_len & 0xFFu);
    std::memcpy(out.data() + 2u, rtp_data, rtp_len);
    return out;
}

} // namespace gb28181
