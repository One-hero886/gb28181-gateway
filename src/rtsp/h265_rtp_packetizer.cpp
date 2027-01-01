#include "rtsp/h265_rtp_packetizer.h"

#include "rtp/rtp_packet.h"

#include <algorithm>
#include <cstring>

namespace gb28181 {
namespace {

constexpr size_t kRtpHeaderBytes = 12u;
constexpr size_t kMaxInterleavedRtpBytes = 65535u;
constexpr size_t kMaxRtpPayloadLimit = kMaxInterleavedRtpBytes - kRtpHeaderBytes;
constexpr uint8_t kH265FuNalType = 49u;

void WriteRtpHeader(uint8_t* dst,
                    bool marker,
                    uint8_t payload_type,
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

H265RtpPacketizer::H265RtpPacketizer(uint32_t ssrc,
                                     uint8_t payload_type,
                                     uint16_t initial_seq,
                                     size_t max_rtp_payload_size)
    : ssrc_(ssrc),
      payload_type_(static_cast<uint8_t>(payload_type & 0x7Fu)),
      seq_(initial_seq),
      max_rtp_payload_size_(
          std::clamp(max_rtp_payload_size, kMinRtpPayloadSize, kMaxRtpPayloadLimit)) {
    slices_.reserve(8);
    pkt_buf_.reserve(kRtpHeaderBytes + max_rtp_payload_size_);
}

void H265RtpPacketizer::PacketizeFrame(const MediaFrame& frame,
                                       const std::vector<uint8_t>& vps,
                                       const std::vector<uint8_t>& sps,
                                       const std::vector<uint8_t>& pps,
                                       const PacketCallback& on_packet) {
    if (!on_packet || frame.avcc_payload.empty()) {
        return;
    }

    slices_.clear();
    const uint8_t* base = frame.avcc_payload.data();
    const size_t total = frame.avcc_payload.size();
    size_t offset = 0;

    while (total - offset >= 4u) {
        const uint32_t nalu_len = ReadBe32(base + offset);
        offset += 4u;
        if (nalu_len == 0) {
            continue;
        }
        if (nalu_len > total - offset) {
            break;
        }
        if (nalu_len >= 2u) {
            slices_.push_back(NaluSlice{base + offset, nalu_len});
        }
        offset += nalu_len;
    }

    if (slices_.empty()) {
        return;
    }

    const uint32_t rtp_ts =
        static_cast<uint32_t>(static_cast<uint64_t>(frame.pts_90k) & 0xFFFFFFFFULL);

    if (frame.is_keyframe) {
        if (vps.size() >= 2u && !EmitNalu(vps.data(), vps.size(), rtp_ts, /*is_last_nalu=*/false, on_packet)) {
            return;
        }
        if (sps.size() >= 2u && !EmitNalu(sps.data(), sps.size(), rtp_ts, /*is_last_nalu=*/false, on_packet)) {
            return;
        }
        if (pps.size() >= 2u && !EmitNalu(pps.data(), pps.size(), rtp_ts, /*is_last_nalu=*/false, on_packet)) {
            return;
        }
    }

    for (size_t i = 0; i < slices_.size(); ++i) {
        const bool is_last_nalu = (i + 1 == slices_.size());
        if (!EmitNalu(slices_[i].data, slices_[i].len, rtp_ts, is_last_nalu, on_packet)) {
            return;
        }
    }
}

bool H265RtpPacketizer::EmitNalu(const uint8_t* nalu,
                                 size_t len,
                                 uint32_t timestamp,
                                 bool is_last_nalu,
                                 const PacketCallback& on_packet) {
    if (nalu == nullptr || len < 2u) {
        return true;
    }

    if (len <= max_rtp_payload_size_) {
        pkt_buf_.resize(kRtpHeaderBytes + len);
        WriteRtpHeader(pkt_buf_.data(), is_last_nalu, payload_type_, seq_++, timestamp, ssrc_);
        std::memcpy(pkt_buf_.data() + kRtpHeaderBytes, nalu, len);
        return on_packet(pkt_buf_.data(), pkt_buf_.size());
    }

    // RFC 7798 §4.4.3 FU fragmentation: 2B PayloadHdr (Type=49, preserving F/LayerId/TID) + 1B FU header.
    const uint8_t h0 = nalu[0];
    const uint8_t h1 = nalu[1];
    const uint8_t orig_type = static_cast<uint8_t>((h0 >> 1) & 0x3Fu);
    const uint8_t fu_hdr0 = static_cast<uint8_t>((h0 & 0x81u) | (kH265FuNalType << 1));
    const uint8_t fu_hdr1 = h1;
    const size_t max_frag = max_rtp_payload_size_ - 3u;

    size_t pos = 2u;
    while (pos < len) {
        const size_t chunk = std::min(max_frag, len - pos);
        const bool is_first = (pos == 2u);
        const bool is_end = (pos + chunk == len);
        uint8_t fu_hdr2 = orig_type;
        if (is_first) {
            fu_hdr2 |= 0x80u; // S=1
        }
        if (is_end) {
            fu_hdr2 |= 0x40u; // E=1
        }
        const bool marker = is_last_nalu && is_end;

        pkt_buf_.resize(kRtpHeaderBytes + 3u + chunk);
        WriteRtpHeader(pkt_buf_.data(), marker, payload_type_, seq_++, timestamp, ssrc_);
        pkt_buf_[kRtpHeaderBytes] = fu_hdr0;
        pkt_buf_[kRtpHeaderBytes + 1u] = fu_hdr1;
        pkt_buf_[kRtpHeaderBytes + 2u] = fu_hdr2;
        std::memcpy(pkt_buf_.data() + kRtpHeaderBytes + 3u, nalu + pos, chunk);
        if (!on_packet(pkt_buf_.data(), pkt_buf_.size())) {
            return false;
        }
        pos += chunk;
    }
    return true;
}

} // namespace gb28181
