#include "rtsp/g711_rtp_packetizer.h"

#include <algorithm>
#include <cstring>

namespace gb28181 {
namespace {

constexpr size_t kRtpHeaderBytes = 12;

uint8_t PayloadTypeForAudioCodec(AudioCodec codec) {
    switch (codec) {
        case AudioCodec::G711A: return 8u;
        case AudioCodec::G711U: return 0u;
        case AudioCodec::None:  return 0xFFu;
    }
    return 0xFFu;
}

void WriteRtpHeader(uint8_t* dst,
                    uint8_t payload_type,
                    bool marker,
                    uint16_t seq,
                    uint32_t timestamp,
                    uint32_t ssrc) {
    dst[0] = 0x80u; // V=2, P=0, X=0, CC=0
    dst[1] = static_cast<uint8_t>((marker ? 0x80u : 0x00u) | (payload_type & 0x7Fu));
    dst[2] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(seq & 0xFFu);
    dst[4] = static_cast<uint8_t>((timestamp >> 24) & 0xFFu);
    dst[5] = static_cast<uint8_t>((timestamp >> 16) & 0xFFu);
    dst[6] = static_cast<uint8_t>((timestamp >> 8) & 0xFFu);
    dst[7] = static_cast<uint8_t>(timestamp & 0xFFu);
    dst[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFFu);
    dst[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFFu);
    dst[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFFu);
    dst[11] = static_cast<uint8_t>(ssrc & 0xFFu);
}

} // namespace

uint32_t Pts90kToAudio8k(int64_t pts_90k) {
    if (pts_90k <= 0) {
        return 0u;
    }
    const uint64_t v = static_cast<uint64_t>(pts_90k);
    const uint64_t sec = v / 90000ULL;
    const uint64_t rem = v % 90000ULL;
    const uint64_t samples = sec * 8000ULL + (rem * 8000ULL) / 90000ULL;
    return static_cast<uint32_t>(samples & 0xFFFFFFFFULL);
}

G711RtpPacketizer::G711RtpPacketizer(AudioCodec codec,
                                     uint32_t ssrc,
                                     uint16_t initial_seq)
    : codec_(codec),
      ssrc_(ssrc),
      payload_type_(PayloadTypeForAudioCodec(codec)),
      seq_(initial_seq) {
    pkt_buf_.reserve(kRtpHeaderBytes + kG711PacketBytes);
}

bool G711RtpPacketizer::PacketizeFrame(const AudioFrame& frame,
                                       const PacketCallback& on_packet) {
    if (!on_packet || codec_ == AudioCodec::None || payload_type_ > 127u ||
        frame.payload.empty()) {
        return false;
    }
    if (frame.codec != AudioCodec::None && frame.codec != codec_) {
        return false;
    }

    const uint32_t base_ts = Pts90kToAudio8k(frame.pts_90k);
    size_t offset = 0;
    while (offset < frame.payload.size()) {
        const size_t chunk = std::min(kG711PacketBytes, frame.payload.size() - offset);
        const uint32_t rtp_ts = static_cast<uint32_t>(base_ts + static_cast<uint32_t>(offset));
        const bool marker = first_packet_;

        pkt_buf_.resize(kRtpHeaderBytes + chunk);
        WriteRtpHeader(pkt_buf_.data(), payload_type_, marker, seq_++, rtp_ts, ssrc_);
        std::memcpy(pkt_buf_.data() + kRtpHeaderBytes, frame.payload.data() + offset, chunk);

        first_packet_ = false;
        has_sent_packet_ = true;
        last_rtp_ts_ = rtp_ts;
        ++packets_sent_;
        octets_sent_ += static_cast<uint32_t>(chunk);
        offset += chunk;

        if (!on_packet(pkt_buf_.data(), pkt_buf_.size())) {
            return false;
        }
    }
    return true;
}

} // namespace gb28181
