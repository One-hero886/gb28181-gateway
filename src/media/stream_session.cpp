#include "media/stream_session.h"

#include "rtp/rtp_tcp_passive_receiver.h"
#include "rtp/rtp_udp_receiver.h"

#include <algorithm>
#include <utility>

namespace gb28181 {
namespace {

struct DestroyGuard {
    bool** slot;
    bool* prev;
    bool destroyed{false};

    explicit DestroyGuard(bool*& flag_slot) : slot(&flag_slot), prev(flag_slot) {
        *slot = &destroyed;
    }
    ~DestroyGuard() {
        if (destroyed) {
            if (prev != nullptr) {
                *prev = true;
            }
        } else {
            *slot = prev;
        }
    }
};

VideoCodec MapPsVideoCodec(PsCodecType codec) {
    switch (codec) {
        case PsCodecType::H264: return VideoCodec::H264;
        case PsCodecType::H265: return VideoCodec::H265;
        default:                return VideoCodec::Unknown;
    }
}

AudioCodec MapPsAudioCodec(PsCodecType codec) {
    switch (codec) {
        case PsCodecType::G711A: return AudioCodec::G711A;
        case PsCodecType::G711U: return AudioCodec::G711U;
        default:                 return AudioCodec::None;
    }
}

} // namespace

const char* StreamStateName(StreamState state) {
    switch (state) {
        case StreamState::Init:      return "Init";
        case StreamState::Inviting:  return "Inviting";
        case StreamState::Streaming: return "Streaming";
        case StreamState::IdleWait:  return "IdleWait";
        case StreamState::Closing:   return "Closing";
    }
    return "Unknown";
}

StreamSession::StreamSession(EventLoop& loop,
                             SipServer& sip_server,
                             PortPool& port_pool,
                             std::string channel_id,
                             std::string call_id,
                             uint16_t rtp_port,
                             uint32_t ssrc,
                             StreamSessionConfig config,
                             CloseRequestCallback on_close_request,
                             RtpTransportMode transport_mode,
                             std::string expected_peer_ip,
                             std::string parent_device_id)
    : loop_(loop),
      sip_server_(sip_server),
      port_pool_(port_pool),
      channel_id_(std::move(channel_id)),
      parent_device_id_(parent_device_id.empty() ? channel_id_ : std::move(parent_device_id)),
      call_id_(std::move(call_id)),
      rtp_port_(rtp_port),
      ssrc_(ssrc),
      config_(config),
      on_close_request_(std::move(on_close_request)),
      transport_mode_(transport_mode),
      expected_peer_ip_(std::move(expected_peer_ip)),
      ps_demuxer_(
          [this](const PsVideoFrame& frame) { OnPsVideoFrame(frame); },
          [this](const PsAudioFrame& frame) { OnPsAudioFrame(frame); }),
      media_source_(config_.max_gop_bytes, [this]() { OnMediaReady(); }) {}

StreamSession::~StreamSession() {
    if (destroyed_flag_ != nullptr) {
        *destroyed_flag_ = true;
    }
    if (state_ != StreamState::Closing) {
        Close(0, "Session Destroyed", true);
    }
}

bool StreamSession::Start() {
    if (state_ != StreamState::Init || rtp_port_ == 0) {
        return false;
    }

    if (transport_mode_ == RtpTransportMode::TcpPassive) {
        rtp_receiver_ = std::make_unique<RtpTcpPassiveReceiver>(
            loop_,
            rtp_port_,
            ssrc_,
            [this](uint16_t seq, uint32_t ts, const uint8_t* payload, size_t len) {
                OnRtpPayload(seq, ts, payload, len);
            },
            [this](const char* reason) {
                if (state_ != StreamState::Closing) {
                    RequestClose(502, reason, true);
                }
            },
            expected_peer_ip_,
            config_.rtp_recv_buf_bytes,
            config_.tcp_max_frames_per_tick,
            sip_server_.config().bind_ip);
    } else {
        rtp_receiver_ = std::make_unique<RtpUdpReceiver>(
            loop_,
            rtp_port_,
            ssrc_,
            [this](uint16_t seq, uint32_t ts, const uint8_t* payload, size_t len) {
                OnRtpPayload(seq, ts, payload, len);
            },
            config_.rtp_reorder_window,
            config_.rtp_reorder_timeout_ms,
            config_.rtp_recv_buf_bytes);
    }

    if (!rtp_receiver_->Start()) {
        rtp_receiver_.reset();
        return false;
    }

    if (!sip_server_.SendInvite(channel_id_, rtp_port_, ssrc_, call_id_, 1, transport_mode_)) {
        rtp_receiver_->Stop();
        rtp_receiver_.reset();
        return false;
    }

    state_ = StreamState::Inviting;
    last_rtp_ms_ = EventLoop::NowMs();

    const uint64_t inv_timeout = std::max<uint64_t>(config_.invite_timeout_ms, 1);
    invite_timer_id_ = loop_.RunAfter(inv_timeout, [this]() {
        invite_timer_id_ = 0;
        if (state_ == StreamState::Inviting) {
            RequestClose(504, "Invite Timeout", true);
        }
    });
    return true;
}

void StreamSession::AddSink(MediaSink* sink) {
    if (sink == nullptr || state_ == StreamState::Closing) {
        return;
    }

    DestroyGuard guard(destroyed_flag_);
    media_source_.AddSink(sink);
    if (guard.destroyed) return;

    if (state_ == StreamState::IdleWait && media_source_.sink_count() > 0) {
        if (idle_timer_id_ != 0) {
            loop_.CancelTimer(idle_timer_id_);
            idle_timer_id_ = 0;
        }
        state_ = StreamState::Streaming;
    } else if (state_ == StreamState::Streaming && media_source_.sink_count() == 0) {
        EnterIdleWait();
    }
}

void StreamSession::RemoveSink(MediaSink* sink) {
    if (sink == nullptr || state_ == StreamState::Closing) {
        return;
    }

    media_source_.RemoveSink(sink);
    if (media_source_.sink_count() == 0) {
        if (state_ == StreamState::Streaming) {
            EnterIdleWait();
        } else if (state_ == StreamState::Inviting) {
            RequestClose(0, "No Subscribers", true);
        }
    }
}

void StreamSession::OnInviteOk(const SipDialog& dialog) {
    if (state_ == StreamState::Closing) {
        return;
    }
    if (transport_mode_ == RtpTransportMode::TcpPassive && dialog.has_answer_sdp) {
        if (dialog.answer_transport != RtpTransportMode::TcpPassive ||
            dialog.answer_setup == "passive") {
            RequestClose(502, "Incompatible 200 OK SDP Transport", true);
            return;
        }
    }
    if (dialog.ssrc != 0 && dialog.ssrc != ssrc_) {
        ssrc_ = dialog.ssrc;
        if (rtp_receiver_) {
            rtp_receiver_->SetExpectedSsrc(ssrc_);
        }
        if (state_ == StreamState::Inviting) {
            ps_demuxer_.Reset();
        }
    }
}

void StreamSession::Close(int error_status, const char* reason, bool send_bye) {
    if (state_ == StreamState::Closing) {
        return;
    }
    state_ = StreamState::Closing;

    CancelAllTimers();

    if (rtp_receiver_) {
        rtp_receiver_->Stop();
    }

    if (send_bye && !call_id_.empty()) {
        sip_server_.SendBye(call_id_);
    }

    if (rtp_port_ != 0) {
        const uint16_t port = rtp_port_;
        rtp_port_ = 0;
        port_pool_.Release(port);
    }

    if (media_source_.sink_count() > 0) {
        media_source_.NotifyError(error_status != 0 ? error_status : 503,
                                  reason != nullptr ? reason : "Stream Closed");
    }
}

StreamStatsSnapshot StreamSession::Stats() const {
    StreamStatsSnapshot snap;
    snap.device_id = parent_device_id_;
    snap.channel_id = channel_id_;
    snap.state = StreamStateName(state_);
    snap.transport = RtpTransportModeName(transport_mode_);
    const VideoCodec vc = (media_source_.video_codec() != VideoCodec::Unknown)
                              ? media_source_.video_codec()
                              : MapPsVideoCodec(ps_demuxer_.detected_video_codec());
    const AudioCodec ac = (media_source_.audio_codec() != AudioCodec::None)
                              ? media_source_.audio_codec()
                              : MapPsAudioCodec(ps_demuxer_.detected_audio_codec());
    snap.video_codec = VideoCodecName(vc);
    snap.audio_codec = AudioCodecName(ac);
    snap.rtp_port = rtp_port_;
    snap.ssrc = ssrc_;
    snap.sinks = media_source_.sink_count();
    if (rtp_receiver_) {
        const auto rstats = rtp_receiver_->Stats();
        snap.rtp_received = rstats.total_received;
        snap.rtp_reordered = rstats.reordered_recovered;
        snap.rtp_lost = rstats.lost_packets;
    }
    snap.frames = media_source_.total_frames();
    return snap;
}

void StreamSession::OnRtpPayload(uint16_t, uint32_t, const uint8_t* payload, size_t len) {
    if (state_ == StreamState::Closing || payload == nullptr || len == 0) {
        return;
    }
    last_rtp_ms_ = EventLoop::NowMs();
    ps_demuxer_.Feed(payload, len);
}

void StreamSession::OnMediaReady() {
    if (state_ != StreamState::Inviting) {
        return;
    }
    if (invite_timer_id_ != 0) {
        loop_.CancelTimer(invite_timer_id_);
        invite_timer_id_ = 0;
    }
    state_ = StreamState::Streaming;
    last_rtp_ms_ = EventLoop::NowMs();
    ArmUpstreamTimer();
}

void StreamSession::OnPsVideoFrame(const PsVideoFrame& frame) {
    if (state_ == StreamState::Closing) {
        return;
    }

    DestroyGuard guard(destroyed_flag_);
    media_source_.SetAudioCodec(MapPsAudioCodec(ps_demuxer_.detected_audio_codec()));
    const VideoCodec frame_codec =
        (frame.codec == PsCodecType::H265) ? VideoCodec::H265 : VideoCodec::H264;
    media_source_.PushAnnexBFrame(frame.pts_ms,
                                  frame.dts_ms,
                                  frame.annexb_data.data(),
                                  frame.annexb_data.size(),
                                  frame.pts_90k,
                                  frame.dts_90k,
                                  frame_codec);
    if (guard.destroyed) return;

    if (state_ == StreamState::Streaming && media_source_.sink_count() == 0) {
        EnterIdleWait();
    }
}

void StreamSession::OnPsAudioFrame(const PsAudioFrame& frame) {
    if (state_ == StreamState::Closing) {
        return;
    }
    const AudioCodec codec = MapPsAudioCodec(frame.codec);
    if (codec == AudioCodec::None || frame.payload.empty()) {
        return;
    }

    DestroyGuard guard(destroyed_flag_);
    media_source_.PushAudioFrame(codec, frame.pts_ms, frame.pts_90k,
                                 frame.payload.data(), frame.payload.size());
    if (guard.destroyed) return;

    if (state_ == StreamState::Streaming && media_source_.sink_count() == 0) {
        EnterIdleWait();
    }
}

void StreamSession::RequestClose(int error_status, const char* reason, bool send_bye) {
    if (!on_close_request_) {
        return;
    }
    // Copy callback and key to stack so destroying this StreamSession inside the callback is UAF-safe.
    CloseRequestCallback cb = on_close_request_;
    const std::string ch = channel_id_;
    cb(ch, error_status, reason, send_bye);
}

void StreamSession::CancelAllTimers() {
    if (invite_timer_id_ != 0) {
        loop_.CancelTimer(invite_timer_id_);
        invite_timer_id_ = 0;
    }
    if (upstream_timer_id_ != 0) {
        loop_.CancelTimer(upstream_timer_id_);
        upstream_timer_id_ = 0;
    }
    if (idle_timer_id_ != 0) {
        loop_.CancelTimer(idle_timer_id_);
        idle_timer_id_ = 0;
    }
}

void StreamSession::ArmUpstreamTimer() {
    if (upstream_timer_id_ != 0) {
        loop_.CancelTimer(upstream_timer_id_);
        upstream_timer_id_ = 0;
    }
    const uint64_t timeout = std::max<uint64_t>(config_.upstream_timeout_ms, 10);
    const uint64_t interval = std::min<uint64_t>(250, std::max<uint64_t>(10, timeout / 4));
    upstream_timer_id_ = loop_.RunEvery(interval, [this, timeout]() {
        if (state_ != StreamState::Streaming && state_ != StreamState::IdleWait) {
            return;
        }
        const uint64_t now = EventLoop::NowMs();
        if (now >= last_rtp_ms_ && (now - last_rtp_ms_) >= timeout) {
            RequestClose(504, "Upstream RTP Timeout", true);
        }
    });
}

void StreamSession::EnterIdleWait() {
    state_ = StreamState::IdleWait;
    if (idle_timer_id_ != 0) {
        loop_.CancelTimer(idle_timer_id_);
        idle_timer_id_ = 0;
    }
    const uint64_t idle_ms = std::max<uint64_t>(config_.idle_timeout_ms, 1);
    idle_timer_id_ = loop_.RunAfter(idle_ms, [this]() {
        idle_timer_id_ = 0;
        if (state_ == StreamState::IdleWait && media_source_.sink_count() == 0) {
            RequestClose(0, "Idle Timeout", true);
        }
    });
}

} // namespace gb28181
