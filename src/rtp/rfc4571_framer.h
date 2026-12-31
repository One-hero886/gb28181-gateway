#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace gb28181 {

enum class Rfc4571Status {
    Ok,
    NeedMoreData,
    FrameTooShort,
    BufferOverflow
};

// Pure RFC 4571 incremental framer: [2B big-endian length L][L bytes RTP packet].
// Handles arbitrary byte-level fragmentation and multi-frame coalescing with a per-call budget.
class Rfc4571Framer {
public:
    static constexpr size_t kMinRtpFrameBytes = 12;
    static constexpr size_t kDefaultMaxBufferBytes = 2 * 1024 * 1024;
    using FrameCallback = std::function<void(const uint8_t* frame_data, size_t frame_len)>;

    explicit Rfc4571Framer(size_t max_buffer_bytes = kDefaultMaxBufferBytes);

    Rfc4571Status Feed(const uint8_t* data,
                       size_t len,
                       const FrameCallback& on_frame,
                       size_t max_frames = 256);

    // Drains already-buffered frames without appending new bytes (used after hitting max_frames).
    Rfc4571Status Drain(const FrameCallback& on_frame, size_t max_frames = 256);

    void Reset();

    size_t buffered_bytes() const { return buf_.size() - read_offset_; }
    bool has_complete_frame() const;
    // True if buffered bytes hold either a complete frame or an immediately detectable framing/size error.
    bool has_pending_drain() const;

private:
    void CompactIfNeeded(size_t incoming_len = 0);

    size_t max_buffer_bytes_{kDefaultMaxBufferBytes};
    std::vector<uint8_t> buf_;
    size_t read_offset_{0};
};

// Builds a single RFC 4571 framed RTP packet: 2-byte big-endian length + RTP payload.
std::vector<uint8_t> BuildRfc4571Frame(const uint8_t* rtp_data, size_t rtp_len);

} // namespace gb28181
