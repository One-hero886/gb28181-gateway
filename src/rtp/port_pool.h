#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace gb28181 {

class PortPool {
public:
    PortPool(uint16_t min_port, uint16_t max_port);

    std::optional<uint16_t> AcquireEvenPort();
    void Release(uint16_t port);
    size_t FreeCount() const;

private:
    uint16_t min_even_{0};
    uint16_t max_even_{0};
    std::vector<uint8_t> in_use_;
    size_t free_count_{0};
    size_t next_idx_{0};
};

} // namespace gb28181
