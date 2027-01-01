#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

namespace gb28181 {

enum class PsCodecType : uint8_t {
    Unknown = 0x00,
    H264 = 0x1B,
    H265 = 0x24,
    G711A = 0x90,
    G711U = 0x91
};

// Maps MPEG-PS Program Stream Map (0xBC) stream_type byte to PsCodecType.
PsCodecType MapPsStreamType(uint8_t stream_type);

// Parses a single MPEG-PS Program Stream Map packet (00 00 01 BC ...) into out_map.
// On malformed/truncated input returns false without modifying out_map.
bool ParsePsProgramStreamMap(const uint8_t* p,
                             size_t total_len,
                             std::unordered_map<uint8_t, PsCodecType>& out_map);

struct PsVideoFrame {
    PsCodecType codec{PsCodecType::H264};
    int64_t pts_90k{0};
    int64_t dts_90k{0};
    int64_t pts_ms{0};
    int64_t dts_ms{0};
    std::vector<uint8_t> annexb_data;
};

struct PsAudioFrame {
    PsCodecType codec{PsCodecType::Unknown};
    int64_t pts_90k{0};
    int64_t pts_ms{0};
    std::vector<uint8_t> payload;
};

struct PsDemuxStats {
    uint64_t pack_headers{0};
    uint64_t system_headers{0};
    uint64_t psm_count{0};
    uint64_t padding_packets{0};
    uint64_t video_pes_packets{0};
    uint64_t audio_pes_packets{0};
    uint64_t ignored_non_h264_pes{0};
    uint64_t assembled_frames{0};
    uint64_t audio_frames{0};
    uint64_t buffer_overflows{0};
};

class PsDemuxer {
public:
    static constexpr size_t kMaxBufferBytes = 16 * 1024 * 1024;
    static constexpr size_t kG711FrameBytes = 160;
    static constexpr int64_t kG711FrameDuration90k = 1800; // 20ms @ 90kHz
    using VideoFrameCallback = std::function<void(const PsVideoFrame&)>;
    using AudioFrameCallback = std::function<void(const PsAudioFrame&)>;

    explicit PsDemuxer(VideoFrameCallback cb, AudioFrameCallback audio_cb = nullptr);
    ~PsDemuxer();

    PsDemuxer(const PsDemuxer&) = delete;
    PsDemuxer& operator=(const PsDemuxer&) = delete;
    PsDemuxer(PsDemuxer&&) = delete;
    PsDemuxer& operator=(PsDemuxer&&) = delete;

    void Feed(const uint8_t* data, size_t len);
    void Flush();
    void Reset();

    const PsDemuxStats& stats() const { return stats_; }
    const std::unordered_map<uint8_t, PsCodecType>& stream_map() const { return stream_map_; }
    PsCodecType detected_video_codec() const;
    PsCodecType detected_audio_codec() const;

    static std::optional<int64_t> ParsePesTimestamp(const uint8_t* p, size_t len);

private:
    struct PesPtsMarker {
        uint64_t es_start_offset{0};
        uint64_t es_end_offset{0};
        int64_t pts_90k{0};
        int64_t dts_90k{0};
    };

    struct NaluPos {
        size_t sc_pos{0};
        size_t sc_len{0};
        uint8_t nal_type{0};
        bool first_mb_zero{false};
        bool first_mb_checked{false};
    };

    struct AuStart {
        size_t sc_pos{0};
        size_t sc_len{0};
        size_t nalu_idx{0};
    };

    size_t ParseBuffer(bool flush_all);
    bool ParsePsm(const uint8_t* p, size_t total_len);
    bool ParseVideoPes(uint8_t stream_id, const uint8_t* p, size_t total_len);
    bool ParseAudioPes(uint8_t stream_id, const uint8_t* p, size_t total_len);
    int64_t UnwrapTimestamp33(int64_t raw_dts_33);
    int64_t UnwrapAudioTimestamp33(int64_t raw_pts_33);
    void DeliverPendingAudioFrames();
    void ScanNewNalus();
    void ScanNewAuBoundaries(bool flush_all);
    void ExtractAccessUnits(bool flush_all);
    void ClearEsState(bool keep_tail_for_resync);

    VideoFrameCallback on_video_frame_;
    AudioFrameCallback on_audio_frame_;
    std::vector<uint8_t> buffer_;
    size_t zero_len_pes_scan_pos_{0};
    std::unordered_map<uint8_t, PsCodecType> stream_map_;
    std::optional<uint8_t> active_video_stream_id_;
    PsCodecType active_video_codec_{PsCodecType::H264};
    std::optional<uint8_t> active_audio_stream_id_;
    PsCodecType active_audio_codec_{PsCodecType::Unknown};
    std::vector<uint8_t> audio_buf_;
    bool has_audio_pts_ref_{false};
    int64_t last_audio_pts_unwrapped_{0};
    bool has_audio_next_pts_{false};
    int64_t next_audio_pts_90k_{0};
    std::vector<PsAudioFrame> pending_audio_frames_;
    PsDemuxStats stats_;

    std::vector<uint8_t> es_buf_;
    std::vector<NaluPos> es_nalus_;
    std::vector<AuStart> au_starts_;
    size_t es_scan_pos_{0};
    size_t au_scan_idx_{0};
    bool seen_vcl_{false};
    uint64_t es_base_offset_{0};
    std::deque<PesPtsMarker> pts_queue_;

    bool has_dts_ref_{false};
    int64_t last_dts_unwrapped_{0};
    int64_t last_emitted_pts_90k_{0};
    int64_t last_emitted_dts_90k_{0};
    bool has_emitted_frame_{false};
    uint64_t reset_gen_{0};
    bool* destroyed_flag_{nullptr};
};

} // namespace gb28181
