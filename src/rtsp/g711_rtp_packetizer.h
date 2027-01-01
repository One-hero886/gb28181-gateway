#pragma once

#include "media/media_frame.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace gb28181 {

// Converts a 90kHz MPEG-PS timestamp to an 8kHz G.711 RTP timestamp without 64-bit overflow.
uint32_t Pts90kToAudio8k(int64_t pts_90k);

// RFC 3551 G.711A (PCMA, PT=8) / G.711U (PCMU, PT=0) RTP packetizer at 8000 Hz mono (160B / 20ms).
class G711RtpPacketizer {
public:
    static constexpr size_t kG711PacketBytes = 160;
    // Returns false to stop packetizing immediately (safe if caller disconnects/destroys session).
    using PacketCallback = std::function<bool(const uint8_t* rtp_data, size_t rtp_len)>;

    explicit G711RtpPacketizer(AudioCodec codec,
                               uint32_t ssrc,
                               uint16_t initial_seq = 1);

    bool PacketizeFrame(const AudioFrame& frame, const PacketCallback& on_packet);

    AudioCodec codec() const { return codec_; }
    uint32_t ssrc() const { return ssrc_; }
    uint8_t payload_type() const { return payload_type_; }
    uint16_t next_seq() const { return seq_; }
    uint32_t packets_sent() const { return packets_sent_; }
    uint32_t octets_sent() const { return octets_sent_; }
    uint32_t last_rtp_ts() const { return last_rtp_ts_; }
    bool has_sent_packet() const { return has_sent_packet_; }

private:
    AudioCodec codec_{AudioCodec::None};
    uint32_t ssrc_{0};
    uint8_t payload_type_{0xFF};
    uint16_t seq_{1};
    bool first_packet_{true};
    bool has_sent_packet_{false};
    uint32_t last_rtp_ts_{0};
    uint32_t packets_sent_{0};
    uint32_t octets_sent_{0};
    std::vector<uint8_t> pkt_buf_;
};

} // namespace gb28181
