#pragma once

#include "media/media_frame.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace gb28181 {

// Zero-copy RFC 7798 H.265 (HEVC) RTP packetizer over immutable 4B length-prefixed MediaFrame::avcc_payload.
// Emits Single NALU (<= max_rtp_payload_size) or 3-byte-header FU (Type=49), inlines VPS/SPS/PPS before IRAP,
// sets Marker=1 only on the final packet of each Access Unit, and uses raw 90kHz pts_90k.
class H265RtpPacketizer {
public:
    static constexpr size_t kDefaultMaxRtpPayloadSize = 1400;
    static constexpr size_t kMinRtpPayloadSize = 16;
    // Returns false to stop packetizing immediately (safe if caller disconnects/destroys session).
    using PacketCallback = std::function<bool(const uint8_t* rtp_data, size_t rtp_len)>;

    explicit H265RtpPacketizer(uint32_t ssrc,
                               uint8_t payload_type = 96,
                               uint16_t initial_seq = 0,
                               size_t max_rtp_payload_size = kDefaultMaxRtpPayloadSize);

    void PacketizeFrame(const MediaFrame& frame,
                        const std::vector<uint8_t>& vps,
                        const std::vector<uint8_t>& sps,
                        const std::vector<uint8_t>& pps,
                        const PacketCallback& on_packet);

    uint32_t ssrc() const { return ssrc_; }
    uint8_t payload_type() const { return payload_type_; }
    uint16_t next_seq() const { return seq_; }
    size_t max_rtp_payload_size() const { return max_rtp_payload_size_; }

private:
    struct NaluSlice {
        const uint8_t* data{nullptr};
        size_t len{0};
    };

    bool EmitNalu(const uint8_t* nalu,
                  size_t len,
                  uint32_t timestamp,
                  bool is_last_nalu,
                  const PacketCallback& on_packet);

    uint32_t ssrc_{0};
    uint8_t payload_type_{96};
    uint16_t seq_{0};
    size_t max_rtp_payload_size_{kDefaultMaxRtpPayloadSize};
    std::vector<NaluSlice> slices_;
    std::vector<uint8_t> pkt_buf_;
};

} // namespace gb28181
