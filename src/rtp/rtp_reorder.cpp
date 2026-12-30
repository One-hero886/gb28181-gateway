#include "rtp/rtp_reorder.h"

#include <limits>
#include <utility>

namespace gb28181 {

size_t RtpReorderBuffer::NormalizeWindowSize(size_t requested) {
    if (requested <= 8) return 8;
    if (requested >= 16384) return 16384;
    size_t p = 8;
    while (p < requested && p < 16384) {
        p <<= 1;
    }
    return p;
}

RtpReorderBuffer::RtpReorderBuffer(OrderedCallback cb, size_t window_size, uint64_t max_wait_ms)
    : on_ordered_(std::move(cb)),
      window_size_(NormalizeWindowSize(window_size)),
      window_mask_(window_size_ - 1),
      max_wait_ms_(max_wait_ms),
      slots_(window_size_) {}

RtpReorderBuffer::~RtpReorderBuffer() {
    if (destroyed_flag_) {
        *destroyed_flag_ = true;
    }
}

void RtpReorderBuffer::Reset() {
    for (auto& s : slots_) {
        s.occupied = false;
        s.payload.clear();
    }
    buffered_count_ = 0;
    initialized_ = false;
    expected_seq_ = 0;
}

void RtpReorderBuffer::AdvanceExpectedSeq() {
    if (expected_seq_ == 65535) {
        stats_.wrap_arounds++;
    }
    expected_seq_ = static_cast<uint16_t>(expected_seq_ + 1);
}

bool RtpReorderBuffer::DeliverDirect(const RtpPacketView& pkt) {
    AdvanceExpectedSeq();
    stats_.delivered_packets++;
    if (!on_ordered_) return true;

    // Copy callback onto stack so destroying `this` inside callback cannot free running lambda captures
    auto cb = on_ordered_;
    bool destroyed = false;
    bool* prev = destroyed_flag_;
    destroyed_flag_ = &destroyed;
    cb(pkt.seq, pkt.timestamp, pkt.payload, pkt.payload_len);
    if (destroyed) {
        if (prev) *prev = true;
        return false;
    }
    destroyed_flag_ = prev;
    return true;
}

bool RtpReorderBuffer::DrainContiguous() {
    while (buffered_count_ > 0) {
        Slot& s = slots_[expected_seq_ & window_mask_];
        if (!s.occupied || s.seq != expected_seq_) {
            break;
        }
        s.occupied = false;
        buffered_count_--;
        stats_.delivered_packets++;
        stats_.reordered_recovered++;

        const uint16_t seq = s.seq;
        const uint32_t ts = s.timestamp;
        std::vector<uint8_t> data;
        data.swap(s.payload);

        AdvanceExpectedSeq();
        if (on_ordered_) {
            auto cb = on_ordered_;
            bool destroyed = false;
            bool* prev = destroyed_flag_;
            destroyed_flag_ = &destroyed;
            cb(seq, ts, data.data(), data.size());
            if (destroyed) {
                if (prev) *prev = true;
                return false;
            }
            destroyed_flag_ = prev;
        }
    }
    return true;
}

bool RtpReorderBuffer::SkipToNextOccupied() {
    size_t steps = 0;
    while (buffered_count_ > 0 && steps < window_size_) {
        Slot& s = slots_[expected_seq_ & window_mask_];
        if (s.occupied && s.seq == expected_seq_) {
            break;
        }
        stats_.lost_packets++;
        AdvanceExpectedSeq();
        steps++;
    }
    return DrainContiguous();
}

void RtpReorderBuffer::Push(const RtpPacketView& pkt, uint64_t now_ms) {
    stats_.total_received++;

    if (!initialized_) {
        initialized_ = true;
        expected_seq_ = pkt.seq;
        DeliverDirect(pkt);
        return;
    }

    const int32_t diff = SeqDiff(pkt.seq, expected_seq_);
    if (diff < 0) {
        stats_.stale_or_duplicate++;
        return;
    }

    if (diff == 0) {
        if (!DeliverDirect(pkt)) return;
        DrainContiguous();
        return;
    }

    while (static_cast<int32_t>(SeqDiff(pkt.seq, expected_seq_)) >=
           static_cast<int32_t>(window_size_)) {
        Slot& s = slots_[expected_seq_ & window_mask_];
        if (s.occupied && s.seq == expected_seq_) {
            if (!DrainContiguous()) return;
        } else {
            stats_.lost_packets++;
            AdvanceExpectedSeq();
        }
    }
    if (!DrainContiguous()) return;

    if (SeqDiff(pkt.seq, expected_seq_) == 0) {
        if (!DeliverDirect(pkt)) return;
        DrainContiguous();
        return;
    }

    Slot& slot = slots_[pkt.seq & window_mask_];
    if (slot.occupied && slot.seq == pkt.seq) {
        stats_.stale_or_duplicate++;
        return;
    }
    slot.occupied = true;
    slot.seq = pkt.seq;
    slot.timestamp = pkt.timestamp;
    slot.arrival_ms = now_ms;
    slot.payload.assign(pkt.payload, pkt.payload + pkt.payload_len);
    buffered_count_++;
}

void RtpReorderBuffer::CheckTimeout(uint64_t now_ms) {
    while (buffered_count_ > 0) {
        uint64_t oldest_arrival = std::numeric_limits<uint64_t>::max();
        for (const auto& s : slots_) {
            if (s.occupied && s.arrival_ms < oldest_arrival) {
                oldest_arrival = s.arrival_ms;
            }
        }
        if (now_ms < oldest_arrival || (now_ms - oldest_arrival) < max_wait_ms_) {
            break;
        }
        if (!SkipToNextOccupied()) return;
    }
}

void RtpReorderBuffer::Flush() {
    while (buffered_count_ > 0) {
        if (!SkipToNextOccupied()) return;
    }
}

} // namespace gb28181
