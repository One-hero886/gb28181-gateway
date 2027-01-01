#pragma once

#include "demux/ps_demuxer.h"
#include "media/media_source.h"
#include "reactor/event_loop.h"
#include "rtp/port_pool.h"
#include "rtp/rtp_receiver.h"
#include "sip/sip_server.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace gb28181 {

enum class StreamState {
    Init,
    Inviting,
    Streaming,
    IdleWait,
    Closing
};

const char* StreamStateName(StreamState state);

struct StreamSessionConfig {
    uint64_t invite_timeout_ms{5000};
    uint64_t upstream_timeout_ms{10000};
    uint64_t idle_timeout_ms{15000};
    size_t rtp_reorder_window{64};
    uint64_t rtp_reorder_timeout_ms{40};
    int rtp_recv_buf_bytes{4 * 1024 * 1024};
    size_t max_gop_bytes{MediaSource::kDefaultMaxGopBytes};
    RtpTransportMode default_transport{RtpTransportMode::Udp};
    size_t tcp_max_frames_per_tick{256};
};

struct StreamStatsSnapshot {
    std::string device_id;
    std::string channel_id;
    std::string state;
    std::string transport{"udp"};
    std::string video_codec{"unknown"};
    std::string audio_codec{"none"};
    uint16_t rtp_port{0};
    uint32_t ssrc{0};
    size_t sinks{0};
    uint64_t rtp_received{0};
    uint64_t rtp_reordered{0};
    uint64_t rtp_lost{0};
    uint64_t frames{0};
};

class StreamSession {
public:
    using CloseRequestCallback = std::function<void(const std::string& channel_id,
                                                    int error_status,
                                                    const char* reason,
                                                    bool send_bye)>;

    StreamSession(EventLoop& loop,
                  SipServer& sip_server,
                  PortPool& port_pool,
                  std::string channel_id,
                  std::string call_id,
                  uint16_t rtp_port,
                  uint32_t ssrc,
                  StreamSessionConfig config,
                  CloseRequestCallback on_close_request,
                  RtpTransportMode transport_mode = RtpTransportMode::Udp,
                  std::string expected_peer_ip = "",
                  std::string parent_device_id = "");
    ~StreamSession();

    StreamSession(const StreamSession&) = delete;
    StreamSession& operator=(const StreamSession&) = delete;
    StreamSession(StreamSession&&) = delete;
    StreamSession& operator=(StreamSession&&) = delete;

    // Starts UDP or TCP Passive receiver, sends INVITE, and arms invite_timeout_ms timer.
    bool Start();

    void AddSink(MediaSink* sink);
    void RemoveSink(MediaSink* sink);

    void OnInviteOk(const SipDialog& dialog);

    // Idempotent atomic teardown: cancels timers, stops receiver fd, optional BYE, releases port once, notifies sinks.
    void Close(int error_status, const char* reason, bool send_bye);

    StreamState state() const { return state_; }
    const std::string& device_id() const { return parent_device_id_; }
    const std::string& channel_id() const { return channel_id_; }
    const std::string& call_id() const { return call_id_; }
    uint16_t rtp_port() const { return rtp_port_; }
    uint32_t ssrc() const { return ssrc_; }
    size_t sink_count() const { return media_source_.sink_count(); }
    StreamStatsSnapshot Stats() const;

private:
    void OnRtpPayload(uint16_t seq, uint32_t ts, const uint8_t* payload, size_t len);
    void OnPsVideoFrame(const PsVideoFrame& frame);
    void OnPsAudioFrame(const PsAudioFrame& frame);
    void OnMediaReady();
    void RequestClose(int error_status, const char* reason, bool send_bye);
    void CancelAllTimers();
    void ArmUpstreamTimer();
    void EnterIdleWait();

    EventLoop& loop_;
    SipServer& sip_server_;
    PortPool& port_pool_;
    std::string channel_id_;
    std::string parent_device_id_;
    std::string call_id_;
    uint16_t rtp_port_{0};
    uint32_t ssrc_{0};
    StreamSessionConfig config_;
    CloseRequestCallback on_close_request_;
    RtpTransportMode transport_mode_{RtpTransportMode::Udp};
    std::string expected_peer_ip_;

    StreamState state_{StreamState::Init};
    std::unique_ptr<IRtpReceiver> rtp_receiver_;
    PsDemuxer ps_demuxer_;
    MediaSource media_source_;

    TimerId invite_timer_id_{0};
    TimerId upstream_timer_id_{0};
    TimerId idle_timer_id_{0};
    uint64_t last_rtp_ms_{0};
    bool* destroyed_flag_{nullptr};
};

} // namespace gb28181
