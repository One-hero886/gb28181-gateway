#include "demux/ps_demuxer.h"

#include "demux/h264_utils.h"
#include "demux/h265_utils.h"

#include <algorithm>
#include <utility>

namespace gb28181 {
namespace {

constexpr int64_t kPtsMod = int64_t{1} << 33;      // 8589934592
constexpr int64_t kPtsHalf = int64_t{1} << 32;     // 4294967296
constexpr int64_t kDefaultFrameDuration90k = 3600; // 40ms (25fps) fallback step at 90kHz

inline uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline int64_t WrapDiff33(int64_t diff) {
    if (diff < -kPtsHalf) {
        return diff + kPtsMod;
    }
    if (diff > kPtsHalf) {
        return diff - kPtsMod;
    }
    return diff;
}

inline bool IsPsStartCodeId(uint8_t id) {
    // 0xB9=ProgramEnd, 0xBA=Pack, 0xBB=SysHdr, 0xBC=PSM, 0xBD/BE/BF=Private/Padding,
    // 0xC0..0xDF=Audio PES, 0xE0..0xEF=Video PES
    return id >= 0xB9 && id <= 0xEF;
}

inline bool IsVclNal(uint8_t nal_type, bool is_h265) {
    return is_h265 ? IsH265VclNal(nal_type)
                   : (nal_type == kH264NalNonIdr || nal_type == kH264NalIdr);
}

inline bool IsAuPrefixNal(uint8_t nal_type, bool is_h265) {
    return is_h265 ? IsH265AuPrefixNal(nal_type)
                   : (nal_type == kH264NalAud || nal_type == kH264NalSps ||
                      nal_type == kH264NalPps || nal_type == kH264NalSei);
}

// Find next MPEG-PS start code (00 00 01 <0xB9..0xEF>), ignoring H.264 NALU start codes (0x00..0x7F)
size_t FindPsStartCode(const uint8_t* data, size_t size, size_t from) {
    for (size_t i = from; i + 3 < size; ++i) {
        if (data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x01 &&
            IsPsStartCodeId(data[i + 3])) {
            return i;
        }
    }
    return size;
}

} // namespace

PsCodecType MapPsStreamType(uint8_t stream_type) {
    switch (stream_type) {
        case 0x1B: return PsCodecType::H264;
        case 0x24: return PsCodecType::H265;
        case 0x90: return PsCodecType::G711A;
        case 0x91: return PsCodecType::G711U;
        default:   return PsCodecType::Unknown;
    }
}

bool ParsePsProgramStreamMap(const uint8_t* p,
                             size_t total_len,
                             std::unordered_map<uint8_t, PsCodecType>& out_map) {
    // ISO/IEC 13818-1 Table 2-35: 4B start code + 2B length + 2B flags + 2B ps_info_len + 2B es_map_len + 4B CRC32 = 16B min.
    if (!p || total_len < 16) {
        return false;
    }
    if (p[0] != 0x00 || p[1] != 0x00 || p[2] != 0x01 || p[3] != 0xBC) {
        return false;
    }
    const size_t psm_end = 6u + static_cast<size_t>(ReadBe16(p + 4));
    if (psm_end != total_len) {
        return false;
    }
    const size_t body_end = psm_end - 4u; // Reserve mandatory 4-byte CRC_32

    size_t offset = 8;
    if (body_end - offset < 2) {
        return false;
    }
    const uint16_t ps_info_len = ReadBe16(p + offset);
    offset += 2;
    if (static_cast<size_t>(ps_info_len) > body_end - offset) {
        return false;
    }
    offset += static_cast<size_t>(ps_info_len);
    if (body_end - offset < 2) {
        return false;
    }

    const uint16_t es_map_len = ReadBe16(p + offset);
    offset += 2;
    if (static_cast<size_t>(es_map_len) > body_end - offset) {
        return false;
    }
    const size_t es_map_end = offset + static_cast<size_t>(es_map_len);

    std::vector<std::pair<uint8_t, PsCodecType>> parsed;
    while (offset < es_map_end) {
        if (es_map_end - offset < 4) {
            return false;
        }
        const uint8_t stream_type = p[offset];
        const uint8_t es_id = p[offset + 1];
        const uint16_t es_info_len = ReadBe16(p + offset + 2);
        offset += 4;
        if (static_cast<size_t>(es_info_len) > es_map_end - offset) {
            return false;
        }
        offset += static_cast<size_t>(es_info_len);
        parsed.emplace_back(es_id, MapPsStreamType(stream_type));
    }

    out_map.clear();
    for (const auto& entry : parsed) {
        out_map[entry.first] = entry.second;
    }
    return true;
}

PsDemuxer::PsDemuxer(VideoFrameCallback cb, AudioFrameCallback audio_cb)
    : on_video_frame_(std::move(cb)), on_audio_frame_(std::move(audio_cb)) {}

PsDemuxer::~PsDemuxer() {
    if (destroyed_flag_) {
        *destroyed_flag_ = true;
    }
}

std::optional<int64_t> PsDemuxer::ParsePesTimestamp(const uint8_t* p, size_t len) {
    if (!p || len < 5) {
        return std::nullopt;
    }
    // ISO 13818-1 marker bits at bit 0 of bytes 0, 2, 4 must be 1
    if ((p[0] & 0x01) == 0 || (p[2] & 0x01) == 0 || (p[4] & 0x01) == 0) {
        return std::nullopt;
    }

    uint64_t ts = 0;
    ts |= (static_cast<uint64_t>(p[0] & 0x0E) << 29);
    ts |= (static_cast<uint64_t>(p[1]) << 22);
    ts |= (static_cast<uint64_t>(p[2] & 0xFE) << 14);
    ts |= (static_cast<uint64_t>(p[3]) << 7);
    ts |= (static_cast<uint64_t>(p[4] & 0xFE) >> 1);
    return static_cast<int64_t>(ts);
}

void PsDemuxer::Feed(const uint8_t* data, size_t len) {
    if (!data || len == 0) {
        return;
    }
    buffer_.insert(buffer_.end(), data, data + len);

    const uint64_t prev_es_end = es_base_offset_ + es_buf_.size();
    const size_t consumed = ParseBuffer(/*flush_all=*/false);
    if (consumed > 0) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(consumed));
        zero_len_pes_scan_pos_ = (zero_len_pes_scan_pos_ > consumed) ? (zero_len_pes_scan_pos_ - consumed) : 0;
    }

    // Drop undelimited PS buffer above 16MB, releasing backing capacity while keeping 3 tail bytes for resync
    if (buffer_.size() > kMaxBufferBytes) {
        stats_.buffer_overflows++;
        std::vector<uint8_t>(buffer_.end() - 3, buffer_.end()).swap(buffer_);
        zero_len_pes_scan_pos_ = 0;
    }

    bool destroyed = false;
    bool* prev_flag = destroyed_flag_;
    destroyed_flag_ = &destroyed;
    const uint64_t gen = reset_gen_;

    if (es_base_offset_ + es_buf_.size() != prev_es_end) {
        ExtractAccessUnits(/*flush_all=*/false);
        if (destroyed) {
            if (prev_flag) {
                *prev_flag = true;
            }
            return;
        }
    }
    if (reset_gen_ == gen && !pending_audio_frames_.empty()) {
        DeliverPendingAudioFrames();
        if (destroyed) {
            if (prev_flag) {
                *prev_flag = true;
            }
            return;
        }
    }
    destroyed_flag_ = prev_flag;
}

void PsDemuxer::Flush() {
    const size_t consumed = ParseBuffer(/*flush_all=*/true);
    if (consumed > 0) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(consumed));
    }
    buffer_.clear();
    zero_len_pes_scan_pos_ = 0;

    bool destroyed = false;
    bool* prev_flag = destroyed_flag_;
    destroyed_flag_ = &destroyed;
    const uint64_t gen = reset_gen_;

    ExtractAccessUnits(/*flush_all=*/true);
    if (destroyed) {
        if (prev_flag) {
            *prev_flag = true;
        }
        return;
    }
    if (reset_gen_ == gen && !pending_audio_frames_.empty()) {
        DeliverPendingAudioFrames();
        if (destroyed) {
            if (prev_flag) {
                *prev_flag = true;
            }
            return;
        }
    }
    destroyed_flag_ = prev_flag;
}

void PsDemuxer::Reset() {
    reset_gen_++;
    buffer_.clear();
    zero_len_pes_scan_pos_ = 0;
    stream_map_.clear();
    active_video_stream_id_.reset();
    active_video_codec_ = PsCodecType::H264;
    active_audio_stream_id_.reset();
    active_audio_codec_ = PsCodecType::Unknown;
    audio_buf_.clear();
    has_audio_pts_ref_ = false;
    last_audio_pts_unwrapped_ = 0;
    has_audio_next_pts_ = false;
    next_audio_pts_90k_ = 0;
    pending_audio_frames_.clear();
    stats_ = PsDemuxStats{};
    ClearEsState(/*keep_tail_for_resync=*/false);
    es_base_offset_ = 0;
    has_dts_ref_ = false;
    last_dts_unwrapped_ = 0;
    last_emitted_pts_90k_ = 0;
    last_emitted_dts_90k_ = 0;
    has_emitted_frame_ = false;
}

void PsDemuxer::ClearEsState(bool keep_tail_for_resync) {
    if (keep_tail_for_resync && es_buf_.size() > 3) {
        const size_t discard = es_buf_.size() - 3;
        std::vector<uint8_t>(es_buf_.end() - 3, es_buf_.end()).swap(es_buf_);
        es_base_offset_ += discard;
    } else {
        es_base_offset_ += es_buf_.size();
        std::vector<uint8_t>().swap(es_buf_);
    }
    std::vector<NaluPos>().swap(es_nalus_);
    std::vector<AuStart>().swap(au_starts_);
    es_scan_pos_ = 0;
    au_scan_idx_ = 0;
    seen_vcl_ = false;
    pts_queue_.clear();
}

size_t PsDemuxer::ParseBuffer(bool flush_all) {
    size_t pos = 0;
    const size_t size = buffer_.size();
    const uint8_t* data = buffer_.data();

    while (pos + 4 <= size) {
        if (!(data[pos] == 0x00 && data[pos + 1] == 0x00 && data[pos + 2] == 0x01 &&
              IsPsStartCodeId(data[pos + 3]))) {
            const size_t next = FindPsStartCode(data, size, pos + 1);
            if (next == size) {
                return flush_all ? size : (size > 3 ? size - 3 : 0);
            }
            pos = next;
            if (pos + 4 > size) {
                break;
            }
        }

        const uint8_t stream_id = data[pos + 3];

        // 0xBA: MPEG-2 PS Pack Header (14B + stuffing)
        if (stream_id == 0xBA) {
            if (pos + 5 > size) {
                break;
            }
            if ((data[pos + 4] & 0xC0) == 0x40) {
                if (pos + 14 > size) {
                    break;
                }
                const uint8_t stuffing = data[pos + 13] & 0x07;
                if (pos + 14 + stuffing > size) {
                    break;
                }
                stats_.pack_headers++;
                pos += 14 + stuffing;
                continue;
            }
            // Corrupt bytes mimicking 00 00 01 BA; advance and resync
            pos += 3;
            continue;
        }

        // 0xB9: MPEG Program End Code
        if (stream_id == 0xB9) {
            pos += 4;
            continue;
        }

        if (pos + 6 > size) {
            break;
        }
        const uint16_t packet_len = ReadBe16(data + pos + 4);
        const bool is_video_pes = (stream_id >= 0xE0 && stream_id <= 0xEF);
        const bool is_audio_pes = (stream_id >= 0xC0 && stream_id <= 0xDF);

        // Validate MPEG-2 PES mandatory '10' marker bits (ISO 13818-1 Table 2-17) before trusting packet_len
        if (is_video_pes || (is_audio_pes && packet_len > 0)) {
            if (pos + 7 > size) {
                break;
            }
            if ((data[pos + 6] & 0xC0) != 0x80) {
                pos += 3;
                continue;
            }
        }

        // GB28181 video PES commonly uses PES_packet_length == 0 (unbounded, delimited by next PS start code)
        if (packet_len == 0 && is_video_pes) {
            if (pos + 9 > size) {
                break;
            }
            const size_t payload_offset = 9 + static_cast<size_t>(data[pos + 8]);
            if (pos + payload_offset > size) {
                if (flush_all) {
                    pos = size;
                }
                break;
            }
            const size_t search_from = std::max(pos + payload_offset, zero_len_pes_scan_pos_);
            size_t next = FindPsStartCode(data, size, search_from);
            if (next == size) {
                if (!flush_all) {
                    zero_len_pes_scan_pos_ = (size > 3) ? (size - 3) : 0;
                    break;
                }
                next = size;
            }
            zero_len_pes_scan_pos_ = 0;
            ParseVideoPes(stream_id, data + pos, next - pos);
            pos = next;
            continue;
        }

        const size_t total_len = 6 + static_cast<size_t>(packet_len);
        if (pos + total_len > size) {
            break;
        }

        if (stream_id == 0xBB) {
            stats_.system_headers++;
        } else if (stream_id == 0xBC) {
            stats_.psm_count++;
            ParsePsm(data + pos, total_len);
        } else if (stream_id == 0xBE) {
            stats_.padding_packets++;
        } else if (is_video_pes) {
            ParseVideoPes(stream_id, data + pos, total_len);
        } else if (is_audio_pes) {
            ParseAudioPes(stream_id, data + pos, total_len);
        }

        pos += total_len;
    }

    return pos;
}

bool PsDemuxer::ParsePsm(const uint8_t* p, size_t total_len) {
    return ParsePsProgramStreamMap(p, total_len, stream_map_);
}

PsCodecType PsDemuxer::detected_video_codec() const {
    if (active_video_stream_id_.has_value()) {
        const auto it = stream_map_.find(*active_video_stream_id_);
        if (it != stream_map_.end()) {
            return it->second;
        }
        return PsCodecType::H264;
    }
    uint8_t best_id = 0xFF;
    PsCodecType best = PsCodecType::Unknown;
    for (const auto& kv : stream_map_) {
        if (kv.first >= 0xE0 && kv.first <= 0xEF &&
            (kv.second == PsCodecType::H264 || kv.second == PsCodecType::H265) &&
            kv.first < best_id) {
            best_id = kv.first;
            best = kv.second;
        }
    }
    return best;
}

PsCodecType PsDemuxer::detected_audio_codec() const {
    uint8_t best_id = 0xFF;
    PsCodecType best = PsCodecType::Unknown;
    for (const auto& kv : stream_map_) {
        if (kv.first >= 0xC0 && kv.first <= 0xDF &&
            (kv.second == PsCodecType::G711A || kv.second == PsCodecType::G711U) &&
            kv.first < best_id) {
            best_id = kv.first;
            best = kv.second;
        }
    }
    return best;
}

int64_t PsDemuxer::UnwrapTimestamp33(int64_t raw_dts_33) {
    if (!has_dts_ref_) {
        has_dts_ref_ = true;
        if (has_audio_pts_ref_) {
            const int64_t ref_raw = last_audio_pts_unwrapped_ & (kPtsMod - 1);
            last_dts_unwrapped_ = std::max<int64_t>(
                0, last_audio_pts_unwrapped_ + WrapDiff33(raw_dts_33 - ref_raw));
        } else {
            last_dts_unwrapped_ = raw_dts_33;
        }
        return last_dts_unwrapped_;
    }
    const int64_t last_raw = last_dts_unwrapped_ & (kPtsMod - 1);
    last_dts_unwrapped_ += WrapDiff33(raw_dts_33 - last_raw);
    return last_dts_unwrapped_;
}

int64_t PsDemuxer::UnwrapAudioTimestamp33(int64_t raw_pts_33) {
    if (!has_audio_pts_ref_) {
        has_audio_pts_ref_ = true;
        if (has_dts_ref_) {
            const int64_t ref_raw = last_dts_unwrapped_ & (kPtsMod - 1);
            last_audio_pts_unwrapped_ = std::max<int64_t>(
                0, last_dts_unwrapped_ + WrapDiff33(raw_pts_33 - ref_raw));
        } else {
            last_audio_pts_unwrapped_ = raw_pts_33;
        }
        return last_audio_pts_unwrapped_;
    }
    const int64_t last_raw = last_audio_pts_unwrapped_ & (kPtsMod - 1);
    last_audio_pts_unwrapped_ += WrapDiff33(raw_pts_33 - last_raw);
    return last_audio_pts_unwrapped_;
}

bool PsDemuxer::ParseAudioPes(uint8_t stream_id, const uint8_t* p, size_t total_len) {
    stats_.audio_pes_packets++;
    if (total_len < 9 || (p[6] & 0xC0) != 0x80) {
        return false;
    }

    // Without PSM declaration (or non-G.711 audio stream_type), ignore audio per v3 spec.
    const auto it = stream_map_.find(stream_id);
    if (it == stream_map_.end() ||
        (it->second != PsCodecType::G711A && it->second != PsCodecType::G711U)) {
        return false;
    }
    if (active_audio_stream_id_.has_value() && *active_audio_stream_id_ != stream_id) {
        return false;
    }

    const uint8_t pts_dts_flags = (p[7] >> 6) & 0x03;
    const uint8_t hdr_data_len = p[8];
    const size_t payload_offset = 9u + static_cast<size_t>(hdr_data_len);
    if (payload_offset > total_len) {
        return false;
    }

    if (active_audio_stream_id_.has_value() && active_audio_codec_ != it->second) {
        audio_buf_.clear();
        has_audio_next_pts_ = false;
    }
    active_audio_stream_id_ = stream_id;
    active_audio_codec_ = it->second;

    const uint8_t* payload = p + payload_offset;
    const size_t payload_len = total_len - payload_offset;
    if (payload_len == 0) {
        return true;
    }

    std::optional<int64_t> pes_pts_90k;
    if ((pts_dts_flags == 0x02 || pts_dts_flags == 0x03) && hdr_data_len >= 5) {
        const auto raw_pts = ParsePesTimestamp(p + 9, total_len - 9);
        if (raw_pts.has_value()) {
            pes_pts_90k = UnwrapAudioTimestamp33(*raw_pts);
        }
    }

    if (pes_pts_90k.has_value()) {
        if (audio_buf_.empty()) {
            next_audio_pts_90k_ = *pes_pts_90k;
            has_audio_next_pts_ = true;
        } else {
            const int64_t buffered_ticks =
                static_cast<int64_t>((static_cast<uint64_t>(audio_buf_.size()) * 90000ULL) / 8000ULL);
            if (!has_audio_next_pts_) {
                next_audio_pts_90k_ = std::max<int64_t>(0, *pes_pts_90k - buffered_ticks);
                has_audio_next_pts_ = true;
            } else {
                const int64_t expected_pts = next_audio_pts_90k_ + buffered_ticks;
                const int64_t drift = *pes_pts_90k - expected_pts;
                if (drift > kG711FrameDuration90k || drift < -kG711FrameDuration90k) {
                    // Silence gap / RTP loss discontinuity: discard stale <160B fragment and re-anchor.
                    audio_buf_.clear();
                    next_audio_pts_90k_ = *pes_pts_90k;
                }
            }
        }
    }

    audio_buf_.insert(audio_buf_.end(), payload, payload + payload_len);

    size_t consumed = 0;
    while (audio_buf_.size() - consumed >= kG711FrameBytes) {
        PsAudioFrame frame;
        frame.codec = active_audio_codec_;
        frame.pts_90k = has_audio_next_pts_ ? next_audio_pts_90k_ : 0;
        frame.pts_ms = frame.pts_90k / 90;
        frame.payload.assign(audio_buf_.begin() + static_cast<std::ptrdiff_t>(consumed),
                             audio_buf_.begin() + static_cast<std::ptrdiff_t>(consumed + kG711FrameBytes));
        consumed += kG711FrameBytes;
        if (has_audio_next_pts_) {
            next_audio_pts_90k_ += kG711FrameDuration90k;
        }
        stats_.audio_frames++;
        pending_audio_frames_.push_back(std::move(frame));
    }

    if (consumed > 0) {
        audio_buf_.erase(audio_buf_.begin(), audio_buf_.begin() + static_cast<std::ptrdiff_t>(consumed));
    }
    return true;
}

void PsDemuxer::DeliverPendingAudioFrames() {
    auto ready = std::move(pending_audio_frames_);
    pending_audio_frames_.clear();
    if (!on_audio_frame_ || ready.empty()) {
        return;
    }

    bool destroyed = false;
    bool* prev_flag = destroyed_flag_;
    destroyed_flag_ = &destroyed;
    const uint64_t gen = reset_gen_;
    auto cb = on_audio_frame_;

    for (const auto& frame : ready) {
        cb(frame);
        if (destroyed) {
            if (prev_flag) {
                *prev_flag = true;
            }
            return;
        }
        if (reset_gen_ != gen) {
            destroyed_flag_ = prev_flag;
            return;
        }
    }
    destroyed_flag_ = prev_flag;
}

bool PsDemuxer::ParseVideoPes(uint8_t stream_id, const uint8_t* p, size_t total_len) {
    if (total_len < 9 || (p[6] & 0xC0) != 0x80) {
        return false;
    }

    // Single-video-track demux: accept H.264/H.265 (no PSM falls back to H.264 for v1 compat).
    const auto it = stream_map_.find(stream_id);
    PsCodecType stream_codec = PsCodecType::H264;
    if (it != stream_map_.end()) {
        if (it->second != PsCodecType::H264 && it->second != PsCodecType::H265) {
            stats_.ignored_non_h264_pes++;
            return false;
        }
        stream_codec = it->second;
    }
    if (active_video_stream_id_.has_value() && *active_video_stream_id_ != stream_id) {
        stats_.ignored_non_h264_pes++;
        return false;
    }

    const uint8_t pts_dts_flags = (p[7] >> 6) & 0x03;
    const uint8_t hdr_data_len = p[8];
    const size_t payload_offset = 9 + static_cast<size_t>(hdr_data_len);
    if (payload_offset > total_len) {
        return false;
    }

    if (active_video_stream_id_.has_value() && active_video_codec_ != stream_codec) {
        ClearEsState(/*keep_tail_for_resync=*/false);
    }
    active_video_stream_id_ = stream_id;
    active_video_codec_ = stream_codec;
    stats_.video_pes_packets++;

    const uint8_t* payload = p + payload_offset;
    const size_t payload_len = total_len - payload_offset;
    if (payload_len == 0) {
        return true;
    }

    const uint64_t pes_start_offset = es_base_offset_ + es_buf_.size();
    const uint64_t pes_end_offset = pes_start_offset + payload_len;

    if (pts_dts_flags == 0x02 && hdr_data_len >= 5) {
        const auto raw_pts = ParsePesTimestamp(p + 9, total_len - 9);
        if (raw_pts.has_value()) {
            const int64_t ts = UnwrapTimestamp33(*raw_pts);
            pts_queue_.push_back(PesPtsMarker{pes_start_offset, pes_end_offset, ts, ts});
        }
    } else if (pts_dts_flags == 0x03 && hdr_data_len >= 10) {
        const auto raw_pts = ParsePesTimestamp(p + 9, total_len - 9);
        const auto raw_dts = ParsePesTimestamp(p + 14, total_len - 14);
        if (raw_pts.has_value() && raw_dts.has_value()) {
            const int64_t dts = UnwrapTimestamp33(*raw_dts);
            const int64_t pts = dts + WrapDiff33(*raw_pts - *raw_dts);
            pts_queue_.push_back(PesPtsMarker{pes_start_offset, pes_end_offset, pts, dts});
        }
    }

    es_buf_.insert(es_buf_.end(), payload, payload + payload_len);
    return true;
}

void PsDemuxer::ScanNewNalus() {
    const uint8_t* data = es_buf_.data();
    const size_t size = es_buf_.size();
    const bool is_h265 = (active_video_codec_ == PsCodecType::H265);
    const size_t nal_hdr_bytes = is_h265 ? 2u : 1u;

    if (!es_nalus_.empty()) {
        auto& last = es_nalus_.back();
        if (!last.first_mb_checked && IsVclNal(last.nal_type, is_h265) &&
            last.sc_pos + last.sc_len + nal_hdr_bytes < size) {
            last.first_mb_zero = ((data[last.sc_pos + last.sc_len + nal_hdr_bytes] & 0x80u) != 0);
            last.first_mb_checked = true;
        }
    }

    size_t i = es_scan_pos_;
    while (i + 2 < size) {
        size_t sc_len = 0;
        if (data[i] == 0x00 && data[i + 1] == 0x00) {
            if (data[i + 2] == 0x00) {
                if (i + 3 + nal_hdr_bytes >= size) {
                    break; // Might be partial 4-byte start code 00 00 00 [01 <nal_hdr>]
                }
                if (data[i + 3] == 0x01) {
                    sc_len = 4;
                }
            } else if (data[i + 2] == 0x01) {
                if (i + 2 + nal_hdr_bytes >= size) {
                    break; // Waiting for full NALU header bytes
                }
                sc_len = 3;
            }
        }

        if (sc_len > 0) {
            const uint8_t nal_type = is_h265 ? H265NalType(data[i + sc_len])
                                             : static_cast<uint8_t>(data[i + sc_len] & 0x1Fu);
            // H.265 TRAIL_N has nal_type == 0 and is valid (temporal_id_plus1 in byte 1 is always >= 1);
            // rejecting byte1&0x07 == 0 also skips back-to-back start codes (00 00 00 01 00 00 01 ...).
            const bool valid_nal = is_h265 ? ((data[i + sc_len + 1] & 0x07u) != 0) : (nal_type != 0);
            if (valid_nal) {
                NaluPos np;
                np.sc_pos = i;
                np.sc_len = sc_len;
                np.nal_type = nal_type;
                if (IsVclNal(nal_type, is_h265) && (i + sc_len + nal_hdr_bytes < size)) {
                    np.first_mb_zero = ((data[i + sc_len + nal_hdr_bytes] & 0x80u) != 0);
                    np.first_mb_checked = true;
                }
                es_nalus_.push_back(np);
            }
            i += sc_len;
        } else {
            ++i;
        }
    }
    es_scan_pos_ = i;
}

void PsDemuxer::ScanNewAuBoundaries(bool flush_all) {
    const bool is_h265 = (active_video_codec_ == PsCodecType::H265);
    while (au_scan_idx_ < es_nalus_.size()) {
        const auto& n = es_nalus_[au_scan_idx_];
        const bool is_vcl = IsVclNal(n.nal_type, is_h265);
        if (is_vcl && !n.first_mb_checked && !flush_all) {
            break; // Wait for the slice header byte to know whether first_mb / first_slice == 1
        }

        if (au_starts_.empty()) {
            au_starts_.push_back(AuStart{n.sc_pos, n.sc_len, au_scan_idx_});
        } else if (seen_vcl_ && (IsAuPrefixNal(n.nal_type, is_h265) || (is_vcl && n.first_mb_zero))) {
            au_starts_.push_back(AuStart{n.sc_pos, n.sc_len, au_scan_idx_});
            seen_vcl_ = false;
        }

        if (is_vcl) {
            seen_vcl_ = true;
        }
        au_scan_idx_++;
    }
}

void PsDemuxer::ExtractAccessUnits(bool flush_all) {
    if (es_buf_.size() >= 4) {
        ScanNewNalus();
    }
    ScanNewAuBoundaries(flush_all);

    const bool is_h265 = (active_video_codec_ == PsCodecType::H265);
    const size_t emit_count =
        flush_all ? au_starts_.size() : (au_starts_.size() > 1 ? au_starts_.size() - 1 : 0);

    if (emit_count > 0) {
        std::vector<PsVideoFrame> ready_frames;
        ready_frames.reserve(emit_count);

        for (size_t k = 0; k < emit_count; ++k) {
            const size_t begin = au_starts_[k].sc_pos;
            const size_t end = (k + 1 < au_starts_.size()) ? au_starts_[k + 1].sc_pos : es_buf_.size();
            // Match PTS up to this AU's first VCL header (covers torn start codes & split SPS/PPS + IDR PES
            // without stealing a later PES that only carries trailing bytes of this AU + the next AU)
            const uint64_t au_nal_pos = es_base_offset_ + begin + au_starts_[k].sc_len;
            uint64_t au_match_limit = au_nal_pos;
            const size_t nalu_end = (k + 1 < au_starts_.size()) ? au_starts_[k + 1].nalu_idx : es_nalus_.size();
            for (size_t ni = au_starts_[k].nalu_idx; ni < nalu_end; ++ni) {
                if (IsVclNal(es_nalus_[ni].nal_type, is_h265)) {
                    au_match_limit = es_base_offset_ + es_nalus_[ni].sc_pos + es_nalus_[ni].sc_len +
                                     (is_h265 ? 1u : 0u);
                    break;
                }
            }

            int64_t pts_90k = last_emitted_pts_90k_;
            int64_t dts_90k = last_emitted_dts_90k_;
            while (!pts_queue_.empty() && pts_queue_.front().es_end_offset <= au_nal_pos) {
                pts_queue_.pop_front();
            }
            if (!pts_queue_.empty() && pts_queue_.front().es_start_offset <= au_match_limit) {
                pts_90k = pts_queue_.front().pts_90k;
                dts_90k = pts_queue_.front().dts_90k;
                pts_queue_.pop_front();
            } else if (has_emitted_frame_) {
                dts_90k += kDefaultFrameDuration90k;
                pts_90k = dts_90k;
            }

            last_emitted_pts_90k_ = pts_90k;
            last_emitted_dts_90k_ = dts_90k;
            has_emitted_frame_ = true;

            PsVideoFrame frame;
            frame.codec = active_video_codec_;
            frame.pts_90k = pts_90k;
            frame.dts_90k = dts_90k;
            frame.pts_ms = pts_90k / 90;
            frame.dts_ms = dts_90k / 90;
            frame.annexb_data.assign(es_buf_.begin() + static_cast<std::ptrdiff_t>(begin),
                                     es_buf_.begin() + static_cast<std::ptrdiff_t>(end));
            stats_.assembled_frames++;
            ready_frames.push_back(std::move(frame));
        }

        if (flush_all) {
            ClearEsState(/*keep_tail_for_resync=*/false);
        } else {
            const size_t consumed = au_starts_[emit_count].sc_pos;
            const size_t drop_nalus = au_starts_[emit_count].nalu_idx;
            es_buf_.erase(es_buf_.begin(), es_buf_.begin() + static_cast<std::ptrdiff_t>(consumed));
            es_base_offset_ += consumed;
            es_scan_pos_ = (es_scan_pos_ > consumed) ? (es_scan_pos_ - consumed) : 0;

            es_nalus_.erase(es_nalus_.begin(),
                            es_nalus_.begin() + static_cast<std::ptrdiff_t>(drop_nalus));
            for (auto& np : es_nalus_) {
                np.sc_pos -= consumed;
            }

            au_starts_.erase(au_starts_.begin(),
                             au_starts_.begin() + static_cast<std::ptrdiff_t>(emit_count));
            for (auto& au : au_starts_) {
                au.sc_pos -= consumed;
                au.nalu_idx -= drop_nalus;
            }
            au_scan_idx_ = (au_scan_idx_ > drop_nalus) ? (au_scan_idx_ - drop_nalus) : 0;
        }

        if (on_video_frame_) {
            bool destroyed = false;
            bool* prev_flag = destroyed_flag_;
            destroyed_flag_ = &destroyed;
            const uint64_t gen = reset_gen_;
            auto cb = on_video_frame_;

            for (const auto& frame : ready_frames) {
                cb(frame);
                if (destroyed) {
                    if (prev_flag) {
                        *prev_flag = true;
                    }
                    return;
                }
                if (reset_gen_ != gen) {
                    destroyed_flag_ = prev_flag;
                    return;
                }
            }
            destroyed_flag_ = prev_flag;
        }
    }

    if (flush_all) {
        ClearEsState(/*keep_tail_for_resync=*/false);
        return;
    }

    // Bound combined ES bytes + metadata to 16MB to prevent low-bandwidth OOM attacks
    const size_t es_mem = es_buf_.size() +
                          es_nalus_.size() * sizeof(NaluPos) +
                          au_starts_.size() * sizeof(AuStart) +
                          pts_queue_.size() * sizeof(PesPtsMarker);
    if (es_mem > kMaxBufferBytes) {
        stats_.buffer_overflows++;
        ClearEsState(/*keep_tail_for_resync=*/true);
    }
}

} // namespace gb28181
