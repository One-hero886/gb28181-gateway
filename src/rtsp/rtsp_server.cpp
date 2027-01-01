#include "rtsp/rtsp_server.h"

#include "media/media_source.h"
#include "rtsp/g711_rtp_packetizer.h"
#include "rtsp/h264_rtp_packetizer.h"
#include "rtsp/h265_rtp_packetizer.h"
#include "rtsp/rtcp_sr.h"
#include "rtsp/rtsp_sdp.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gb28181 {
namespace {

constexpr const char* kPublicMethods =
    "OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER";

const char* RtspReasonForStatus(int status) {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 413: return "Request Entity Too Large";
        case 454: return "Session Not Found";
        case 455: return "Method Not Valid in This State";
        case 461: return "Unsupported Transport";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default:  return "Internal Server Error";
    }
}

std::string ExtractContentBase(std::string_view req_uri,
                               std::string_view fallback_ip,
                               uint16_t local_port,
                               std::string_view channel_id) {
    std::string authority;
    constexpr std::string_view kScheme = "rtsp://";
    if (req_uri.size() > kScheme.size() &&
        std::equal(kScheme.begin(), kScheme.end(), req_uri.begin(),
                   [](char a, char b) {
                       return a == static_cast<char>((b >= 'A' && b <= 'Z') ? (b - 'A' + 'a') : b);
                   })) {
        const std::string_view rest = req_uri.substr(kScheme.size());
        const size_t slash = rest.find('/');
        const std::string_view raw_auth = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
        if (!raw_auth.empty() && raw_auth.find_first_of(" \t\r\n") == std::string_view::npos) {
            authority.assign(raw_auth);
        }
    }
    if (authority.empty()) {
        const std::string ip = (!fallback_ip.empty() && fallback_ip != "0.0.0.0")
                                   ? std::string(fallback_ip)
                                   : std::string("127.0.0.1");
        authority = ip + ":" + std::to_string(local_port);
    }
    return "rtsp://" + authority + "/live/" + std::string(channel_id) + "/";
}

std::vector<uint8_t> StringToBytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::string FormatSsrcHex(uint32_t ssrc) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(ssrc));
    return std::string(buf);
}

uint64_t NowWallclockUs() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    return (us > 0) ? static_cast<uint64_t>(us) : 0ULL;
}

uint64_t NowMonotonicUs() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    return (us > 0) ? static_cast<uint64_t>(us) : 0ULL;
}

bool InterleavedChannelsOverlap(const RtspTransportSpec& a, const RtspTransportSpec& b) {
    if (a.kind != RtspTransportKind::TcpInterleaved ||
        b.kind != RtspTransportKind::TcpInterleaved) {
        return false;
    }
    return a.interleaved_rtp_ch == b.interleaved_rtp_ch ||
           a.interleaved_rtp_ch == b.interleaved_rtcp_ch ||
           a.interleaved_rtcp_ch == b.interleaved_rtp_ch ||
           a.interleaved_rtcp_ch == b.interleaved_rtcp_ch;
}

} // namespace

class RtspSession : public MediaSink {
public:
    RtspSession(RtspServer& server, int fd, sockaddr_in peer_addr)
        : server_(server), fd_(fd), peer_addr_(peer_addr) {}

    ~RtspSession() override { Shutdown(); }

    RtspSession(const RtspSession&) = delete;
    RtspSession& operator=(const RtspSession&) = delete;

    bool Start() {
        epoll_mask_ = EPOLLIN | EPOLLRDHUP;
        if (!server_.loop_.AddFd(fd_, epoll_mask_, [this](uint32_t events) {
                OnEvent(events);
            })) {
            epoll_mask_ = 0;
            return false;
        }
        ArmIdleTimer();
        return true;
    }

    void Shutdown() {
        if (state_ == ConnState::Closing) {
            return;
        }
        state_ = ConnState::Closing;
        CancelIdleTimer();
        CancelUdpTimer();
        CancelRtcpSrTimer();
        CloseUdpSockets();

        if (fd_ >= 0) {
            const int closing_fd = fd_;
            fd_ = -1;
            epoll_mask_ = 0;
            server_.loop_.DelFd(closing_fd);
            ::close(closing_fd);
        }

        if (subscribed_) {
            subscribed_ = false;
            server_.stream_manager_.Unsubscribe(channel_id_, this);
        }

        ClearPendingGop();
        send_queue_.clear();
        front_offset_ = 0;
        queued_bytes_ = 0;
    }

    void OnStreamReady() override {
        if (state_ == ConnState::Closing || state_ == ConnState::Draining) {
            return;
        }
        stream_ready_ = true;
    }

    void OnVideoConfig(const VideoConfig& cfg) override {
        if (state_ == ConnState::Closing || state_ == ConnState::Draining) {
            return;
        }
        const bool supported =
            (cfg.video_codec == VideoCodec::H264 || cfg.video_codec == VideoCodec::H265);
        if (!supported) {
            if (subscribed_) {
                subscribed_ = false;
                server_.stream_manager_.Unsubscribe(channel_id_, this);
            }
            stream_ready_ = false;
            ClearPendingGop();
            if (state_ == ConnState::PendingDescribe) {
                const std::string resp =
                    BuildRtspResponse(501, "Not Implemented", pending_describe_cseq_);
                state_ = ConnState::Init;
                channel_id_.clear();
                ArmIdleTimer();
                (void)EnqueueBytes(StringToBytes(resp), false);
            } else {
                server_.CloseSession(fd_);
            }
            return;
        }

        if (state_ != ConnState::PendingDescribe &&
            video_config_.video_codec != VideoCodec::Unknown &&
            video_config_.video_codec != cfg.video_codec) {
            // Codec switched after RTSP SDP was already negotiated; close session cleanly.
            server_.CloseSession(fd_);
            return;
        }

        const bool seq_changed = (video_config_.video_codec != cfg.video_codec ||
                                  video_config_.vps != cfg.vps ||
                                  video_config_.sps != cfg.sps ||
                                  video_config_.pps != cfg.pps);
        video_config_ = cfg;
        if (seq_changed) {
            ClearPendingGop();
        }

        const bool has_params = (video_config_.video_codec == VideoCodec::H265)
                                    ? (!video_config_.vps.empty() && !video_config_.sps.empty() &&
                                       !video_config_.pps.empty())
                                    : (!video_config_.sps.empty() && !video_config_.pps.empty());
        if (state_ == ConnState::PendingDescribe && stream_ready_ && has_params) {
            const std::string sdp_ip =
                (!server_.config_.public_ip.empty() && server_.config_.public_ip != "0.0.0.0")
                    ? server_.config_.public_ip
                    : std::string("127.0.0.1");
            const std::string sdp = BuildRtspSdp(channel_id_, sdp_ip, video_config_);
            const std::string resp = BuildRtspResponse(
                200,
                "OK",
                pending_describe_cseq_,
                {{"Content-Type", "application/sdp"},
                 {"Content-Base", content_base_}},
                sdp);
            state_ = ConnState::Described;
            ArmIdleTimer();
            (void)EnqueueBytes(StringToBytes(resp), false);
        }
    }

    void OnSequenceHeader(const std::vector<uint8_t>& sps,
                          const std::vector<uint8_t>& pps) override {
        VideoConfig cfg;
        cfg.video_codec = VideoCodec::H264;
        cfg.sps = sps;
        cfg.pps = pps;
        OnVideoConfig(cfg);
    }

    void OnVideoFrame(const MediaFramePtr& frame) override {
        if (state_ == ConnState::Closing || state_ == ConnState::Draining || !frame ||
            frame->codec != video_config_.video_codec) {
            return;
        }
        if (state_ == ConnState::Described || state_ == ConnState::Ready) {
            // UDP waits for next live IDR on PLAY instead of bursting a cached GOP in one tick.
            if (state_ == ConnState::Ready && video_setup_ &&
                transport_.kind == RtspTransportKind::UdpUnicast) {
                return;
            }
            const size_t fbytes = frame->avcc_payload.size();
            const size_t max_bytes = MaxPendingGopBytes();
            if (frame->is_keyframe) {
                ClearPendingGop();
                if (fbytes <= max_bytes) {
                    pending_gop_.push_back(frame);
                    pending_gop_bytes_ = fbytes;
                } else {
                    pending_gop_capped_ = true;
                }
                return;
            }
            if (pending_gop_capped_ || pending_gop_.empty()) {
                return;
            }
            if (pending_gop_.size() < MediaSource::kMaxGopFrames &&
                fbytes <= max_bytes - pending_gop_bytes_) {
                pending_gop_.push_back(frame);
                pending_gop_bytes_ += fbytes;
            } else {
                // Truncated GOP would break reference chain; discard and wait for next IDR on PLAY.
                ClearPendingGop();
                pending_gop_capped_ = true;
            }
            return;
        }
        if (state_ == ConnState::Playing && video_setup_) {
            if (waiting_for_idr_) {
                if (!frame->is_keyframe) {
                    return;
                }
                waiting_for_idr_ = false;
            }
            (void)SendFrame(*frame);
        }
    }

    void OnAudioFrame(const AudioFramePtr& frame) override {
        if (state_ != ConnState::Playing || !audio_setup_ || !g711_packetizer_ || !frame) {
            return;
        }
        if (video_setup_ && waiting_for_idr_) {
            return;
        }
        (void)SendAudioFrame(*frame);
    }

    void OnStreamError(int http_status, const char* /*reason*/) override {
        if (state_ == ConnState::Closing || state_ == ConnState::Draining) {
            return;
        }
        subscribed_ = false;
        stream_ready_ = false;
        ClearPendingGop();

        if (state_ == ConnState::PendingDescribe) {
            const int status = (http_status >= 400 && http_status <= 599) ? http_status : 502;
            const std::string resp = BuildRtspResponse(
                status, RtspReasonForStatus(status), pending_describe_cseq_);
            state_ = ConnState::Init;
            channel_id_.clear();
            content_base_.clear();
            ArmIdleTimer();
            (void)EnqueueBytes(StringToBytes(resp), false);
            return;
        }

        server_.CloseSession(fd_);
    }

private:
    enum class ConnState {
        Init,
        PendingDescribe,
        Described,
        Ready,
        Playing,
        Draining,
        Closing
    };

    void ClearPendingGop() {
        pending_gop_.clear();
        pending_gop_bytes_ = 0;
        pending_gop_capped_ = false;
    }

    size_t MaxPendingGopBytes() const {
        const size_t cap = MediaSource::kDefaultMaxGopBytes;
        if (server_.config_.slow_client_max_bytes > 0) {
            return std::min<size_t>(
                cap, std::max<size_t>(1u, server_.config_.slow_client_max_bytes / 2u));
        }
        return cap;
    }

    void ArmIdleTimer() {
        CancelIdleTimer();
        if (server_.config_.idle_setup_timeout_ms > 0) {
            idle_timer_id_ = server_.loop_.RunAfter(
                server_.config_.idle_setup_timeout_ms,
                [this]() { OnIdleTimeout(); });
        }
    }

    void ArmFlushTimer() {
        CancelIdleTimer();
        const uint64_t timeout = (server_.config_.idle_setup_timeout_ms > 0)
                                     ? server_.config_.idle_setup_timeout_ms
                                     : 5000u;
        idle_timer_id_ = server_.loop_.RunAfter(timeout, [this]() { OnIdleTimeout(); });
    }

    void CancelIdleTimer() {
        if (idle_timer_id_ != 0) {
            server_.loop_.CancelTimer(idle_timer_id_);
            idle_timer_id_ = 0;
        }
    }

    void OnIdleTimeout() {
        idle_timer_id_ = 0;
        if (state_ == ConnState::Closing ||
            state_ == ConnState::PendingDescribe ||
            state_ == ConnState::Playing) {
            return;
        }
        const auto reason = (state_ == ConnState::Draining)
                                ? RtspServer::CloseReason::Normal
                                : RtspServer::CloseReason::IdleTimeout;
        server_.CloseSession(fd_, reason);
    }

    // Unified drain-and-close path (mirrors HttpFlvSession::SendRawAndClose):
    // immediately unsubscribes media, closes UDP, clears pending GOP, restricts epoll to EPOLLOUT,
    // and arms a bounded flush timeout so half-closed/stalled peers never spin or leak fds.
    bool BeginCloseAfterFlush() {
        if (state_ == ConnState::Closing) {
            return false;
        }
        state_ = ConnState::Draining;
        close_after_flush_ = true;
        CancelUdpTimer();
        CancelRtcpSrTimer();
        CloseUdpSockets();
        ClearPendingGop();
        if (subscribed_) {
            subscribed_ = false;
            server_.stream_manager_.Unsubscribe(channel_id_, this);
        }
        if (send_queue_.empty()) {
            server_.CloseSession(fd_);
            return false;
        }
        UpdateEpollMask(EPOLLOUT);
        ArmFlushTimer();
        return true;
    }

    bool HasUdpTrack() const {
        return (video_setup_ && transport_.kind == RtspTransportKind::UdpUnicast) ||
               (audio_setup_ && audio_transport_.kind == RtspTransportKind::UdpUnicast);
    }

    void ArmUdpTimer() {
        CancelUdpTimer();
        if (!HasUdpTrack() || server_.config_.udp_session_timeout_ms == 0) {
            return;
        }
        last_active_ms_ = EventLoop::NowMs();
        const uint64_t timeout = server_.config_.udp_session_timeout_ms;
        const uint64_t interval = std::min<uint64_t>(1000u, std::max<uint64_t>(10u, timeout / 4u));
        udp_timer_id_ = server_.loop_.RunEvery(interval, [this, timeout]() {
            if (state_ != ConnState::Playing || !HasUdpTrack()) {
                return;
            }
            const uint64_t now = EventLoop::NowMs();
            if (now >= last_active_ms_ && (now - last_active_ms_) >= timeout) {
                server_.CloseSession(fd_, RtspServer::CloseReason::UdpTimeout);
            }
        });
    }

    void CancelUdpTimer() {
        if (udp_timer_id_ != 0) {
            server_.loop_.CancelTimer(udp_timer_id_);
            udp_timer_id_ = 0;
        }
    }

    void ArmRtcpSrTimer() {
        CancelRtcpSrTimer();
        if (server_.config_.rtcp_sr_interval_ms == 0) {
            return;
        }
        rtcp_sr_timer_id_ = server_.loop_.RunEvery(
            server_.config_.rtcp_sr_interval_ms,
            [this]() { OnRtcpSrTimer(); });
    }

    void CancelRtcpSrTimer() {
        if (rtcp_sr_timer_id_ != 0) {
            server_.loop_.CancelTimer(rtcp_sr_timer_id_);
            rtcp_sr_timer_id_ = 0;
        }
    }

    void OnRtcpSrTimer() {
        if (state_ != ConnState::Playing || !has_sr_anchor_) {
            return;
        }
        // Sample monotonic clock once so both tracks derive an identical linear (NTP, RTP) mapping.
        const uint64_t now_mono_us = NowMonotonicUs();
        if (video_setup_ && video_sr_sent_) {
            if (!SendTrackRtcpSr(/*is_audio=*/false, now_mono_us)) {
                return;
            }
        }
        if (audio_setup_ && audio_sr_sent_) {
            (void)SendTrackRtcpSr(/*is_audio=*/true, now_mono_us);
        }
    }

    void CloseUdpSockets() {
        if (udp_fd_ >= 0) {
            ::close(udp_fd_);
            udp_fd_ = -1;
        }
        server_rtp_port_ = 0;
        if (audio_udp_fd_ >= 0) {
            ::close(audio_udp_fd_);
            audio_udp_fd_ = -1;
        }
        audio_server_rtp_port_ = 0;
    }

    bool OpenTrackUdpSocket(int& fd_out,
                            uint16_t& server_port_out,
                            sockaddr_in& rtp_peer_out,
                            sockaddr_in& rtcp_peer_out,
                            const RtspTransportSpec& spec) {
        if (fd_out >= 0) {
            ::close(fd_out);
            fd_out = -1;
        }
        server_port_out = 0;
        int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return false;
        }
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = htons(0);
        if (server_.config_.bind_ip.empty() || server_.config_.bind_ip == "0.0.0.0") {
            local.sin_addr.s_addr = htonl(INADDR_ANY);
        } else if (::inet_pton(AF_INET, server_.config_.bind_ip.c_str(), &local.sin_addr) != 1) {
            ::close(fd);
            return false;
        }
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
            ::close(fd);
            return false;
        }
        socklen_t len = sizeof(local);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) != 0) {
            ::close(fd);
            return false;
        }
        fd_out = fd;
        server_port_out = ntohs(local.sin_port);
        rtp_peer_out = peer_addr_;
        rtp_peer_out.sin_port = htons(spec.client_rtp_port);
        rtcp_peer_out = peer_addr_;
        rtcp_peer_out.sin_port = htons(spec.client_rtcp_port);
        return true;
    }

    std::string SessionHeaderValue() const {
        if (HasUdpTrack() && server_.config_.udp_session_timeout_ms > 0) {
            const uint64_t timeout_sec =
                std::max<uint64_t>(1u, (server_.config_.udp_session_timeout_ms + 999u) / 1000u);
            return session_id_ + ";timeout=" + std::to_string(timeout_sec);
        }
        return session_id_;
    }

    void UpdateEpollMask(uint32_t new_mask) {
        if (fd_ < 0 || new_mask == epoll_mask_) {
            return;
        }
        epoll_mask_ = new_mask;
        server_.loop_.ModFd(fd_, epoll_mask_);
    }

    void OnEvent(uint32_t events) {
        if (state_ == ConnState::Closing) {
            return;
        }
        if ((events & (EPOLLERR | EPOLLHUP)) != 0) {
            server_.CloseSession(fd_);
            return;
        }
        if (state_ != ConnState::Draining && (events & (EPOLLIN | EPOLLRDHUP)) != 0) {
            if (!OnReadable(events)) {
                return;
            }
        }
        if ((events & EPOLLOUT) != 0) {
            OnWritable();
        }
    }

    bool OnReadable(uint32_t events) {
        char buf[4096];
        bool peer_eof = false;
        const size_t max_buf =
            server_.config_.max_request_header_bytes + server_.config_.max_request_body_bytes + 64u;
        while (recv_buf_.size() < max_buf) {
            const size_t to_read = std::min(sizeof(buf), max_buf - recv_buf_.size());
            const ssize_t n = ::recv(fd_, buf, to_read, 0);
            if (n > 0) {
                recv_buf_.append(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                peer_eof = true;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                server_.CloseSession(fd_);
                return false;
            }
        }

        if (state_ == ConnState::PendingDescribe) {
            if (peer_eof || (events & EPOLLRDHUP) != 0) {
                server_.CloseSession(fd_);
                return false;
            }
            // Prevent level-triggered EPOLLIN spin if peer floods recv_buf_ before DESCRIBE finishes.
            if (recv_buf_.size() >= max_buf) {
                return SendErrorAndClose(413, 0);
            }
            return true;
        }

        while (!recv_buf_.empty() && state_ != ConnState::Closing &&
               state_ != ConnState::Draining && state_ != ConnState::PendingDescribe &&
               !close_after_flush_) {
            if (recv_buf_[0] == '$') {
                uint8_t ch = 0;
                std::string_view payload;
                size_t consumed = 0;
                const auto ist = TryConsumeRtspInterleaved(recv_buf_, ch, payload, consumed);
                if (ist == RtspParseStatus::Incomplete) {
                    break;
                }
                if (ist != RtspParseStatus::Complete) {
                    return SendErrorAndClose(400, 0);
                }
                recv_buf_.erase(0, consumed);
                continue;
            }

            RtspRequest req;
            size_t consumed = 0;
            const auto pst = ParseRtspRequest(
                recv_buf_, req, consumed,
                server_.config_.max_request_header_bytes,
                server_.config_.max_request_body_bytes);
            if (pst == RtspParseStatus::Incomplete) {
                break;
            }
            if (pst == RtspParseStatus::TooLarge) {
                return SendErrorAndClose(413, 0);
            }
            if (pst == RtspParseStatus::Invalid) {
                return SendErrorAndClose(400, 0);
            }

            recv_buf_.erase(0, consumed);
            if (!HandleRequest(req)) {
                return false;
            }
        }

        if (state_ != ConnState::Draining && (peer_eof || (events & EPOLLRDHUP) != 0)) {
            return BeginCloseAfterFlush();
        }
        return true;
    }

    bool HandleRequest(const RtspRequest& req) {
        if (!req.cseq.has_value()) {
            return SendErrorAndClose(400, 0);
        }
        const uint32_t cseq = *req.cseq;

        if (state_ != ConnState::Playing) {
            ArmIdleTimer();
        } else if (!session_id_.empty() && req.session == session_id_) {
            last_active_ms_ = EventLoop::NowMs();
        }

        if (req.method == "OPTIONS") {
            const RtspRoute route = RouteRtspUri(req.uri);
            if (route.kind == RtspRouteKind::BadRequest) {
                SendResponse(400, cseq);
                return true;
            }
            SendResponse(200, cseq, {{"Public", kPublicMethods}});
            return true;
        }

        if (req.method == "DESCRIBE") {
            return HandleDescribe(req, cseq);
        }
        if (req.method == "SETUP") {
            return HandleSetup(req, cseq);
        }
        if (req.method == "PLAY") {
            return HandlePlay(req, cseq);
        }
        if (req.method == "GET_PARAMETER") {
            return HandleGetParameter(req, cseq);
        }
        if (req.method == "TEARDOWN") {
            return HandleTeardown(req, cseq);
        }

        SendResponse(501, cseq);
        return true;
    }

    bool HandleDescribe(const RtspRequest& req, uint32_t cseq) {
        if (state_ != ConnState::Init) {
            SendResponse(455, cseq);
            return true;
        }
        const RtspRoute route = RouteRtspUri(req.uri);
        if (route.kind == RtspRouteKind::BadRequest) {
            SendResponse(400, cseq);
            return true;
        }
        if (route.kind != RtspRouteKind::LiveStream || route.track_id.has_value()) {
            SendResponse(404, cseq);
            return true;
        }

        const int my_fd = fd_;
        RtspServer& server = server_;
        CancelIdleTimer();
        state_ = ConnState::PendingDescribe;
        pending_describe_cseq_ = cseq;
        channel_id_ = route.channel_id;
        content_base_ = ExtractContentBase(
            req.uri, server_.config_.public_ip, server_.local_port(), channel_id_);
        subscribed_ = true;
        (void)server.stream_manager_.Subscribe(channel_id_, this, route.transport_override);
        return server.HasSession(my_fd);
    }

    bool HandleSetup(const RtspRequest& req, uint32_t cseq) {
        if (state_ != ConnState::Described && state_ != ConnState::Ready) {
            SendResponse(455, cseq);
            return true;
        }
        if (state_ == ConnState::Ready && (session_id_.empty() || req.session != session_id_)) {
            SendResponse(454, cseq);
            return true;
        }
        const RtspRoute route = RouteRtspUri(req.uri);
        if (route.kind == RtspRouteKind::BadRequest) {
            SendResponse(400, cseq);
            return true;
        }
        if (route.kind != RtspRouteKind::LiveStream || route.channel_id != channel_id_) {
            SendResponse(404, cseq);
            return true;
        }

        const bool is_audio_track = (route.track_id.has_value() && *route.track_id == "trackID=1");
        const bool is_video_track = (!route.track_id.has_value() || *route.track_id == "trackID=0");
        if (!is_video_track && !is_audio_track) {
            SendResponse(404, cseq);
            return true;
        }
        if (is_audio_track) {
            if (video_config_.audio_codec == AudioCodec::None) {
                SendResponse(404, cseq);
                return true;
            }
            if (audio_setup_) {
                SendResponse(455, cseq);
                return true;
            }
        } else if (video_setup_) {
            SendResponse(455, cseq);
            return true;
        }

        const auto parsed_transport = ParseRtspTransport(req.transport);
        if (!parsed_transport.has_value()) {
            SendResponse(461, cseq);
            return true;
        }

        if (is_audio_track && video_setup_ &&
            InterleavedChannelsOverlap(transport_, *parsed_transport)) {
            SendResponse(461, cseq);
            return true;
        }
        if (is_video_track && audio_setup_ &&
            InterleavedChannelsOverlap(audio_transport_, *parsed_transport)) {
            SendResponse(461, cseq);
            return true;
        }

        const uint32_t track_ssrc = server_.NextSsrc();
        const bool created_session = session_id_.empty();
        if (created_session) {
            session_id_ = server_.NextSessionId();
        }

        std::string transport_reply;
        if (parsed_transport->kind == RtspTransportKind::TcpInterleaved) {
            transport_reply = "RTP/AVP/TCP;unicast;interleaved=" +
                              std::to_string(parsed_transport->interleaved_rtp_ch) + "-" +
                              std::to_string(parsed_transport->interleaved_rtcp_ch) +
                              ";ssrc=" + FormatSsrcHex(track_ssrc);
        } else {
            int& fd_slot = is_audio_track ? audio_udp_fd_ : udp_fd_;
            uint16_t& port_slot = is_audio_track ? audio_server_rtp_port_ : server_rtp_port_;
            sockaddr_in& rtp_peer = is_audio_track ? audio_udp_peer_addr_ : udp_peer_addr_;
            sockaddr_in& rtcp_peer = is_audio_track ? audio_udp_rtcp_peer_addr_ : udp_rtcp_peer_addr_;
            if (!OpenTrackUdpSocket(fd_slot, port_slot, rtp_peer, rtcp_peer, *parsed_transport)) {
                if (created_session) {
                    session_id_.clear();
                }
                SendResponse(500, cseq);
                return true;
            }
            const uint16_t srv_rtcp = (port_slot < 65535u)
                                          ? static_cast<uint16_t>(port_slot + 1u)
                                          : port_slot;
            transport_reply = "RTP/AVP;unicast;client_port=" +
                              std::to_string(parsed_transport->client_rtp_port) + "-" +
                              std::to_string(parsed_transport->client_rtcp_port) +
                              ";server_port=" + std::to_string(port_slot) + "-" +
                              std::to_string(srv_rtcp) +
                              ";ssrc=" + FormatSsrcHex(track_ssrc);
        }

        if (is_audio_track) {
            audio_setup_ = true;
            audio_transport_ = *parsed_transport;
            audio_ssrc_ = track_ssrc;
            g711_packetizer_ = std::make_unique<G711RtpPacketizer>(
                video_config_.audio_codec, audio_ssrc_);
        } else {
            video_setup_ = true;
            transport_ = *parsed_transport;
            ssrc_ = track_ssrc;
            if (video_config_.video_codec == VideoCodec::H265) {
                h265_packetizer_ = std::make_unique<H265RtpPacketizer>(ssrc_);
                h264_packetizer_.reset();
            } else {
                h264_packetizer_ = std::make_unique<H264RtpPacketizer>(ssrc_);
                h265_packetizer_.reset();
            }
            if (transport_.kind == RtspTransportKind::UdpUnicast) {
                ClearPendingGop();
            }
        }

        state_ = ConnState::Ready;
        ArmIdleTimer();
        SendResponse(200, cseq,
                     {{"Session", SessionHeaderValue()},
                      {"Transport", transport_reply}});
        return true;
    }

    bool HandlePlay(const RtspRequest& req, uint32_t cseq) {
        if (state_ != ConnState::Ready && state_ != ConnState::Playing) {
            SendResponse(455, cseq);
            return true;
        }
        if (session_id_.empty() || req.session != session_id_) {
            SendResponse(454, cseq);
            return true;
        }
        const RtspRoute route = RouteRtspUri(req.uri);
        if (route.kind == RtspRouteKind::BadRequest) {
            SendResponse(400, cseq);
            return true;
        }
        if (route.kind != RtspRouteKind::LiveStream || route.channel_id != channel_id_) {
            SendResponse(404, cseq);
            return true;
        }

        const bool was_playing = (state_ == ConnState::Playing);
        CancelIdleTimer();
        state_ = ConnState::Playing;

        const bool replay_gop =
            !was_playing &&
            video_setup_ &&
            transport_.kind == RtspTransportKind::TcpInterleaved &&
            !pending_gop_.empty();

        std::string rtp_info;
        if (video_setup_) {
            const uint16_t init_seq = h265_packetizer_
                                          ? h265_packetizer_->next_seq()
                                          : (h264_packetizer_ ? h264_packetizer_->next_seq() : 0u);
            rtp_info = "url=" + content_base_ + "trackID=0;seq=" + std::to_string(init_seq);
            if (replay_gop) {
                rtp_info += ";rtptime=" +
                            std::to_string(static_cast<uint32_t>(pending_gop_.front()->pts_90k));
            }
        }
        if (audio_setup_) {
            if (!rtp_info.empty()) {
                rtp_info += ",";
            }
            const uint16_t audio_seq = g711_packetizer_ ? g711_packetizer_->next_seq() : 1u;
            rtp_info += "url=" + content_base_ + "trackID=1;seq=" + std::to_string(audio_seq);
            if (replay_gop) {
                rtp_info += ";rtptime=" +
                            std::to_string(Pts90kToAudio8k(pending_gop_.front()->pts_90k));
            }
        }

        SendResponse(200, cseq,
                     {{"Session", SessionHeaderValue()},
                      {"Range", "npt=0.000-"},
                      {"RTP-Info", rtp_info}});

        if (!was_playing) {
            ArmUdpTimer();
            ArmRtcpSrTimer();
            if (video_setup_) {
                if (transport_.kind == RtspTransportKind::UdpUnicast) {
                    // Skip single-tick GOP burst over UDP so kernel UDP buffers never overflow; wait for next live IDR.
                    ClearPendingGop();
                    waiting_for_idr_ = true;
                } else {
                    auto gop = std::move(pending_gop_);
                    ClearPendingGop();
                    if (gop.empty()) {
                        waiting_for_idr_ = true;
                    } else {
                        waiting_for_idr_ = false;
                        // Anchor SR clock once to gop.back() and emit initial RTCP SRs for all configured tracks
                        // BEFORE the first RTP packet so clients never see RTP ahead of the initial SR mapping.
                        AnchorSrClock(gop.back()->pts_90k);
                        if (!EnsureInitialRtcpSrs()) {
                            return false;
                        }
                        for (const auto& f : gop) {
                            if (!SendFrame(*f)) {
                                return false; // Slow-client disconnect destroyed this session.
                            }
                        }
                    }
                }
            } else {
                ClearPendingGop();
                waiting_for_idr_ = false;
            }
        }
        return true;
    }

    bool HandleGetParameter(const RtspRequest& req, uint32_t cseq) {
        if (session_id_.empty() || req.session != session_id_) {
            SendResponse(454, cseq);
            return true;
        }
        last_active_ms_ = EventLoop::NowMs();
        SendResponse(200, cseq, {{"Session", SessionHeaderValue()}});
        return true;
    }

    bool HandleTeardown(const RtspRequest& req, uint32_t cseq) {
        if (session_id_.empty() || req.session != session_id_) {
            SendResponse(454, cseq);
            return true;
        }
        SendResponse(200, cseq, {{"Session", session_id_}});
        return BeginCloseAfterFlush();
    }

    void AnchorSrClock(int64_t pts_90k) {
        if (has_sr_anchor_) {
            return;
        }
        has_sr_anchor_ = true;
        sr_anchor_wall_us_ = NowWallclockUs();
        sr_anchor_mono_us_ = NowMonotonicUs();
        sr_anchor_pts_90k_ = pts_90k;
    }

    bool SendTrackRtcpSr(bool is_audio, uint64_t now_mono_us) {
        if (state_ != ConnState::Playing || !has_sr_anchor_) {
            return state_ != ConnState::Closing;
        }
        const uint64_t elapsed_us =
            (now_mono_us >= sr_anchor_mono_us_) ? (now_mono_us - sr_anchor_mono_us_) : 0ULL;
        const int64_t elapsed_90k =
            static_cast<int64_t>((elapsed_us / 1000000ULL) * 90000ULL +
                                 ((elapsed_us % 1000000ULL) * 90ULL) / 1000ULL);
        const int64_t cur_pts_90k = sr_anchor_pts_90k_ + elapsed_90k;

        RtcpSrParams params;
        params.wallclock_us = sr_anchor_wall_us_ + elapsed_us;
        if (is_audio) {
            if (!audio_setup_ || !g711_packetizer_) {
                return true;
            }
            params.ssrc = audio_ssrc_;
            params.rtp_timestamp = Pts90kToAudio8k(cur_pts_90k);
            params.packet_count = g711_packetizer_->packets_sent();
            params.octet_count = g711_packetizer_->octets_sent();
        } else {
            if (!video_setup_) {
                return true;
            }
            params.ssrc = ssrc_;
            params.rtp_timestamp = static_cast<uint32_t>(static_cast<uint64_t>(cur_pts_90k) & 0xFFFFFFFFULL);
            params.packet_count = video_packets_sent_;
            params.octet_count = video_octets_sent_;
        }

        const auto sr = BuildRtcpSr(params);
        const RtspTransportSpec& spec = is_audio ? audio_transport_ : transport_;
        if (spec.kind == RtspTransportKind::TcpInterleaved) {
            std::vector<uint8_t> framed;
            if (!AppendRtspInterleavedFrame(framed, spec.interleaved_rtcp_ch, sr.data(), sr.size())) {
                return true;
            }
            return EnqueueBytes(std::move(framed), true);
        }

        const int ufd = is_audio ? audio_udp_fd_ : udp_fd_;
        const sockaddr_in& rtcp_peer = is_audio ? audio_udp_rtcp_peer_addr_ : udp_rtcp_peer_addr_;
        if (ufd >= 0) {
            (void)::sendto(ufd,
                           sr.data(),
                           sr.size(),
                           0,
                           reinterpret_cast<const sockaddr*>(&rtcp_peer),
                           sizeof(rtcp_peer));
        }
        return true;
    }

    bool EnsureInitialRtcpSrs() {
        if (!has_sr_anchor_) {
            return state_ != ConnState::Closing;
        }
        const bool need_v = video_setup_ && !video_sr_sent_;
        const bool need_a = audio_setup_ && !audio_sr_sent_;
        if (!need_v && !need_a) {
            return true;
        }
        const uint64_t now_mono_us = NowMonotonicUs();
        if (need_v) {
            video_sr_sent_ = true;
            if (!SendTrackRtcpSr(/*is_audio=*/false, now_mono_us)) {
                return false;
            }
        }
        if (need_a) {
            audio_sr_sent_ = true;
            if (!SendTrackRtcpSr(/*is_audio=*/true, now_mono_us)) {
                return false;
            }
        }
        return true;
    }

    // Returns false if this session was closed/destroyed (e.g. slow-client disconnect).
    bool SendFrame(const MediaFrame& frame) {
        if (state_ != ConnState::Playing || !video_setup_ ||
            (!h264_packetizer_ && !h265_packetizer_)) {
            return state_ != ConnState::Closing;
        }

        // Anchor SR clock once (never re-anchor on oscillating B/P-frame PTS) so periodic SRs stay
        // strictly linear and never shift FFmpeg's RTP->PTS mapping backwards.
        AnchorSrClock(frame.pts_90k);
        if (!EnsureInitialRtcpSrs()) {
            return false;
        }

        bool slow_overflow = false;
        auto emit_rtp = [this, &slow_overflow](const uint8_t* rtp_data, size_t rtp_len) -> bool {
            ++video_packets_sent_;
            if (rtp_len > 12u) {
                video_octets_sent_ += static_cast<uint32_t>(rtp_len - 12u);
            }
            if (transport_.kind == RtspTransportKind::TcpInterleaved) {
                std::vector<uint8_t> framed;
                if (!AppendRtspInterleavedFrame(
                        framed, transport_.interleaved_rtp_ch, rtp_data, rtp_len)) {
                    return true;
                }
                if (queued_bytes_ + framed.size() > server_.config_.slow_client_max_bytes) {
                    slow_overflow = true;
                    return false;
                }
                queued_bytes_ += framed.size();
                send_queue_.push_back(std::move(framed));
                UpdateEpollMask(EPOLLIN | EPOLLRDHUP | EPOLLOUT);
                return true;
            }

            if (udp_fd_ >= 0) {
                (void)::sendto(udp_fd_,
                               rtp_data,
                               rtp_len,
                               0,
                               reinterpret_cast<const sockaddr*>(&udp_peer_addr_),
                               sizeof(udp_peer_addr_));
            }
            return true;
        };

        if (frame.codec == VideoCodec::H265 && h265_packetizer_) {
            h265_packetizer_->PacketizeFrame(
                frame, video_config_.vps, video_config_.sps, video_config_.pps, emit_rtp);
        } else if (frame.codec == VideoCodec::H264 && h264_packetizer_) {
            h264_packetizer_->PacketizeFrame(
                frame, video_config_.sps, video_config_.pps, emit_rtp);
        }

        if (slow_overflow) {
            server_.CloseSession(fd_, RtspServer::CloseReason::SlowClient);
            return false;
        }
        return true;
    }

    bool SendAudioFrame(const AudioFrame& frame) {
        if (state_ != ConnState::Playing || !audio_setup_ || !g711_packetizer_) {
            return state_ != ConnState::Closing;
        }
        AnchorSrClock(frame.pts_90k);
        if (!EnsureInitialRtcpSrs()) {
            return false;
        }

        bool slow_overflow = false;
        auto emit_rtp = [this, &slow_overflow](const uint8_t* rtp_data, size_t rtp_len) -> bool {
            if (audio_transport_.kind == RtspTransportKind::TcpInterleaved) {
                std::vector<uint8_t> framed;
                if (!AppendRtspInterleavedFrame(
                        framed, audio_transport_.interleaved_rtp_ch, rtp_data, rtp_len)) {
                    return true;
                }
                if (queued_bytes_ + framed.size() > server_.config_.slow_client_max_bytes) {
                    slow_overflow = true;
                    return false;
                }
                queued_bytes_ += framed.size();
                send_queue_.push_back(std::move(framed));
                UpdateEpollMask(EPOLLIN | EPOLLRDHUP | EPOLLOUT);
                return true;
            }

            if (audio_udp_fd_ >= 0) {
                (void)::sendto(audio_udp_fd_,
                               rtp_data,
                               rtp_len,
                               0,
                               reinterpret_cast<const sockaddr*>(&audio_udp_peer_addr_),
                               sizeof(audio_udp_peer_addr_));
            }
            return true;
        };

        (void)g711_packetizer_->PacketizeFrame(frame, emit_rtp);
        if (slow_overflow) {
            server_.CloseSession(fd_, RtspServer::CloseReason::SlowClient);
            return false;
        }
        return true;
    }

    void SendResponse(int status_code,
                      uint32_t cseq,
                      const std::vector<std::pair<std::string, std::string>>& headers = {},
                      std::string_view body = {}) {
        const std::string raw = BuildRtspResponse(
            status_code, RtspReasonForStatus(status_code), cseq, headers, body);
        (void)EnqueueBytes(StringToBytes(raw), false);
    }

    bool SendErrorAndClose(int status_code, uint32_t cseq) {
        SendResponse(status_code, cseq);
        return BeginCloseAfterFlush();
    }

    bool EnqueueBytes(std::vector<uint8_t> bytes, bool enforce_slow_limit) {
        if (state_ == ConnState::Closing || bytes.empty()) {
            return state_ != ConnState::Closing;
        }
        if (enforce_slow_limit &&
            queued_bytes_ + bytes.size() > server_.config_.slow_client_max_bytes) {
            server_.CloseSession(fd_, RtspServer::CloseReason::SlowClient);
            return false;
        }
        queued_bytes_ += bytes.size();
        send_queue_.push_back(std::move(bytes));
        const uint32_t desired = (state_ == ConnState::Draining)
                                     ? EPOLLOUT
                                     : (EPOLLIN | EPOLLRDHUP | EPOLLOUT);
        UpdateEpollMask(desired);
        return true;
    }

    void OnWritable() {
        if (state_ == ConnState::Closing || fd_ < 0) {
            return;
        }
        const size_t budget = (server_.config_.max_write_bytes_per_tick > 0)
                                  ? server_.config_.max_write_bytes_per_tick
                                  : 65536u;
        size_t sent_this_tick = 0;

        while (!send_queue_.empty() && sent_this_tick < budget) {
            const auto& front = send_queue_.front();
            const size_t rem = front.size() - front_offset_;
            const size_t to_send = std::min(rem, budget - sent_this_tick);
            const ssize_t n = ::send(fd_, front.data() + front_offset_, to_send, MSG_NOSIGNAL);
            if (n > 0) {
                const auto sent = static_cast<size_t>(n);
                front_offset_ += sent;
                queued_bytes_ -= sent;
                sent_this_tick += sent;
                if (front_offset_ == front.size()) {
                    send_queue_.pop_front();
                    front_offset_ = 0;
                }
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                server_.CloseSession(fd_);
                return;
            }
        }

        if (send_queue_.empty()) {
            if (close_after_flush_) {
                server_.CloseSession(fd_);
                return;
            }
            UpdateEpollMask(EPOLLIN | EPOLLRDHUP);
        }
    }

    RtspServer& server_;
    int fd_{-1};
    sockaddr_in peer_addr_{};
    ConnState state_{ConnState::Init};
    uint32_t epoll_mask_{0};
    std::string recv_buf_;
    std::string channel_id_;
    std::string content_base_;
    std::string session_id_;
    uint32_t pending_describe_cseq_{0};
    bool video_setup_{false};
    uint32_t ssrc_{0};
    RtspTransportSpec transport_;
    std::unique_ptr<H264RtpPacketizer> h264_packetizer_;
    std::unique_ptr<H265RtpPacketizer> h265_packetizer_;
    int udp_fd_{-1};
    uint16_t server_rtp_port_{0};
    sockaddr_in udp_peer_addr_{};
    sockaddr_in udp_rtcp_peer_addr_{};
    uint32_t video_packets_sent_{0};
    uint32_t video_octets_sent_{0};
    bool video_sr_sent_{false};

    bool audio_setup_{false};
    uint32_t audio_ssrc_{0};
    RtspTransportSpec audio_transport_;
    std::unique_ptr<G711RtpPacketizer> g711_packetizer_;
    int audio_udp_fd_{-1};
    uint16_t audio_server_rtp_port_{0};
    sockaddr_in audio_udp_peer_addr_{};
    sockaddr_in audio_udp_rtcp_peer_addr_{};
    bool audio_sr_sent_{false};

    bool has_sr_anchor_{false};
    uint64_t sr_anchor_wall_us_{0};
    uint64_t sr_anchor_mono_us_{0};
    int64_t sr_anchor_pts_90k_{0};
    TimerId rtcp_sr_timer_id_{0};

    bool subscribed_{false};
    bool stream_ready_{false};
    bool waiting_for_idr_{false};
    bool close_after_flush_{false};
    TimerId idle_timer_id_{0};
    TimerId udp_timer_id_{0};
    uint64_t last_active_ms_{0};
    VideoConfig video_config_;
    std::vector<MediaFramePtr> pending_gop_;
    size_t pending_gop_bytes_{0};
    bool pending_gop_capped_{false};
    std::deque<std::vector<uint8_t>> send_queue_;
    size_t front_offset_{0};
    size_t queued_bytes_{0};
};

RtspServer::RtspServer(EventLoop& loop,
                       StreamManager& stream_manager,
                       RtspServerConfig config)
    : loop_(loop), stream_manager_(stream_manager), config_(std::move(config)) {}

RtspServer::~RtspServer() {
    Stop();
}

bool RtspServer::Start() {
    if (listen_fd_ >= 0) {
        return true;
    }

    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }

    int reuse = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.bind_port);
    if (config_.bind_ip.empty() || config_.bind_ip == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, config_.bind_ip.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        return false;
    }

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }

    if (::listen(fd, 128) != 0) {
        ::close(fd);
        return false;
    }

    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return false;
    }

    if (!loop_.AddFd(fd, EPOLLIN, [this](uint32_t) { OnListenReadable(); })) {
        ::close(fd);
        return false;
    }

    listen_fd_ = fd;
    local_port_ = ntohs(addr.sin_port);
    return true;
}

void RtspServer::Stop() {
    if (listen_fd_ >= 0) {
        const int fd = listen_fd_;
        listen_fd_ = -1;
        loop_.DelFd(fd);
        ::close(fd);
    }
    local_port_ = 0;

    auto local_sessions = std::move(sessions_);
    sessions_.clear();
    for (auto& kv : local_sessions) {
        if (kv.second) {
            kv.second->Shutdown();
        }
    }
}

void RtspServer::OnListenReadable() {
    const size_t budget = (config_.max_accepts_per_tick > 0) ? config_.max_accepts_per_tick : 64u;
    for (size_t accepted = 0; accepted < budget; ++accepted) {
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        int client_fd = ::accept4(
            listen_fd_, reinterpret_cast<sockaddr*>(&peer), &peer_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (config_.max_connections > 0 && sessions_.size() >= config_.max_connections) {
            ++rejected_connections_;
            ::close(client_fd);
            continue;
        }

        int nodelay = 1;
        (void)::setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        auto session = std::make_unique<RtspSession>(*this, client_fd, peer);
        RtspSession* raw = session.get();
        sessions_.emplace(client_fd, std::move(session));
        if (!raw->Start()) {
            CloseSession(client_fd);
        }
    }
}

void RtspServer::CloseSession(int fd, CloseReason reason) {
    auto it = sessions_.find(fd);
    if (it == sessions_.end()) {
        return;
    }
    if (reason == CloseReason::SlowClient) {
        ++slow_client_disconnects_;
    } else if (reason == CloseReason::IdleTimeout) {
        ++idle_timeout_disconnects_;
    } else if (reason == CloseReason::UdpTimeout) {
        ++udp_timeout_disconnects_;
    }
    std::unique_ptr<RtspSession> owned = std::move(it->second);
    sessions_.erase(it);
    if (owned) {
        owned->Shutdown();
    }
}

bool RtspServer::HasSession(int fd) const {
    return sessions_.find(fd) != sessions_.end();
}

std::string RtspServer::NextSessionId() {
    char buf[32];
    const uint64_t seq = next_session_seq_++;
    std::snprintf(buf, sizeof(buf), "%08X%08X",
                  static_cast<unsigned>((seq >> 32) ^ 0x5A3C19E7u),
                  static_cast<unsigned>((seq & 0xFFFFFFFFu) ^ 0x28181000u));
    return std::string(buf);
}

uint32_t RtspServer::NextSsrc() {
    return next_ssrc_++;
}

} // namespace gb28181
