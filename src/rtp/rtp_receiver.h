#pragma once

#include "rtp/rtp_transport.h"

#include <cstdint>

namespace gb28181 {

struct RtpReceiverStats {
    uint64_t total_received{0};
    uint64_t reordered_recovered{0};
    uint64_t lost_packets{0};
    uint64_t bad_packets{0};
    uint64_t ssrc_mismatches{0};
    uint64_t peer_ip_mismatches{0};
};

class IRtpReceiver {
public:
    virtual ~IRtpReceiver() = default;

    virtual bool Start() = 0;
    virtual void Stop() = 0;
    virtual void SetExpectedSsrc(uint32_t ssrc) = 0;
    virtual RtpReceiverStats Stats() const = 0;
};

} // namespace gb28181
