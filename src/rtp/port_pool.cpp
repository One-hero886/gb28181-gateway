#include "rtp/port_pool.h"

#include <algorithm>

namespace gb28181 {

PortPool::PortPool(uint16_t min_port, uint16_t max_port) {
    if (min_port > max_port) return;
    // Use uint32_t to prevent uint16_t overflow on 65535+1 and exclude port 0
    uint32_t lo = std::max<uint32_t>(2u, min_port);
    if (lo % 2 != 0) lo += 1;
    uint32_t hi = max_port;
    if (hi % 2 != 0) hi -= 1;
    if (lo > hi || hi > 65534u) return;

    min_even_ = static_cast<uint16_t>(lo);
    max_even_ = static_cast<uint16_t>(hi);
    const size_t count = static_cast<size_t>((hi - lo) / 2) + 1;
    in_use_.assign(count, 0);
    free_count_ = count;
}

std::optional<uint16_t> PortPool::AcquireEvenPort() {
    if (free_count_ == 0 || in_use_.empty()) return std::nullopt;
    // shortcut: round-robin linear scan over <= 5001 ports (~us); upgrade to freelist if pool exceeds tens of thousands
    const size_t n = in_use_.size();
    for (size_t step = 0; step < n; ++step) {
        const size_t i = (next_idx_ + step) % n;
        if (in_use_[i] == 0) {
            in_use_[i] = 1;
            free_count_--;
            next_idx_ = (i + 1) % n;
            return static_cast<uint16_t>(min_even_ + i * 2);
        }
    }
    return std::nullopt;
}

void PortPool::Release(uint16_t port) {
    if (in_use_.empty() || port < min_even_ || port > max_even_ || (port % 2 != 0)) {
        return;
    }
    const size_t idx = static_cast<size_t>((port - min_even_) / 2);
    if (in_use_[idx] != 0) {
        in_use_[idx] = 0;
        free_count_++;
    }
}

size_t PortPool::FreeCount() const {
    return free_count_;
}

} // namespace gb28181
