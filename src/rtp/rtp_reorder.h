#pragma once

#include "rtp/rtp_packet.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace gb28181 {

struct RtpReorderStats {
    uint64_t total_received{0};
    uint64_t delivered_packets{0};
    uint64_t reordered_recovered{0};
    uint64_t lost_packets{0};
    uint64_t stale_or_duplicate{0};
    uint64_t wrap_arounds{0};
};

class RtpReorderBuffer {
public:
    using OrderedCallback = std::function<void(uint16_t seq, uint32_t ts,
                                               const uint8_t* payload, size_t len)>;

    // window_size is normalized to a power of 2 in [8, 16384] so it divides 65536 cleanly
    explicit RtpReorderBuffer(OrderedCallback cb,
                              size_t window_size = 64,
                              uint64_t max_wait_ms = 40);
    ~RtpReorderBuffer();

    void Push(const RtpPacketView& pkt, uint64_t now_ms);
    void CheckTimeout(uint64_t now_ms);
    void Flush();
    void Reset();

    size_t window_size() const { return window_size_; }
    const RtpReorderStats& stats() const { return stats_; }

private:
    struct Slot {
        bool occupied{false};
        uint16_t seq{0};
        uint32_t timestamp{0};
        uint64_t arrival_ms{0};
        std::vector<uint8_t> payload;
    };

    static size_t NormalizeWindowSize(size_t requested);
    void AdvanceExpectedSeq();
    bool DeliverDirect(const RtpPacketView& pkt);
    bool DrainContiguous();
    bool SkipToNextOccupied();

    OrderedCallback on_ordered_;
    size_t window_size_;
    size_t window_mask_;
    uint64_t max_wait_ms_;
    std::vector<Slot> slots_;
    bool initialized_{false};
    uint16_t expected_seq_{0};
    size_t buffered_count_{0};
    bool* destroyed_flag_{nullptr};
    RtpReorderStats stats_;
};

} // namespace gb28181
