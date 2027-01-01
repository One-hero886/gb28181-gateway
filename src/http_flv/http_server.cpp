#include "http_flv/http_server.h"

#include "http_flv/flv_muxer.h"
#include "media/media_frame.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace gb28181 {

namespace {

constexpr size_t kMaxIndexHtmlBytes = 1024u * 1024u;

constexpr const char* kFallbackIndexHtml =
    "<!DOCTYPE html><html><head><meta charset=\"UTF-8\">"
    "<title>GB28181 Gateway</title>"
    "<script src=\"https://cdn.jsdelivr.net/npm/flv.js@1.6.2/dist/flv.min.js\"></script>"
    "</head><body><h1>GB28181 HTTP-FLV Gateway</h1>"
    "<input id=\"id\" value=\"34020000001320000001\" size=\"24\">"
    "<button onclick=\"play()\">Play</button>"
    "<div><video id=\"v\" controls autoplay muted playsinline style=\"width:720px;background:#000\"></video></div>"
    "<ul id=\"list\"></ul><pre id=\"st\"></pre>"
    "<script>let p=null;"
    "function play(o){if(p){p.destroy();p=null;}const id=(o||document.getElementById('id').value||'').trim();"
    "document.getElementById('id').value=id;"
    "if(typeof flvjs!=='undefined'&&flvjs.isSupported()){"
    "p=flvjs.createPlayer({type:'flv',isLive:true,hasAudio:false,url:'/live/'+id+'.flv'});"
    "p.attachMediaElement(document.getElementById('v'));p.load();p.play().catch(function(){});}}"
    "fetch('/api/streams').then(r=>r.json()).then(d=>{"
    "document.getElementById('st').textContent=JSON.stringify(d,null,2);"
    "const ul=document.getElementById('list');const items=[];"
    "(d.devices||[]).forEach(dev=>{const chs=Array.isArray(dev.channels)&&dev.channels.length?dev.channels:[{channel_id:dev.device_id,name:'',status:'ON'}];"
    "chs.forEach(c=>{const li=document.createElement('li');const b=document.createElement('button');"
    "b.textContent=(c.status==='OFF'?'OFF ':'Play ')+c.channel_id;b.disabled=(c.status==='OFF');"
    "if(!b.disabled)b.addEventListener('click',()=>play(String(c.channel_id||'')));"
    "li.appendChild(b);items.push(li);});});ul.replaceChildren.apply(ul,items);}).catch(()=>{});"
    "</script></body></html>\n";

const char* ReasonPhraseForStatus(int status) {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 415: return "Unsupported Media Type";
        case 431: return "Request Header Fields Too Large";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "Internal Server Error";
    }
}

std::vector<uint8_t> StringToBytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

} // namespace

class HttpFlvSession : public MediaSink {
public:
    HttpFlvSession(HttpServer& server, int fd) : server_(server), fd_(fd) {}
    ~HttpFlvSession() override { Shutdown(); }

    HttpFlvSession(const HttpFlvSession&) = delete;
    HttpFlvSession& operator=(const HttpFlvSession&) = delete;

    bool Start() {
        const int fd = fd_;
        epoll_mask_ = EPOLLIN | EPOLLRDHUP;
        if (!server_.loop_.AddFd(fd, epoll_mask_, [this](uint32_t events) {
                OnEvent(events);
            })) {
            epoll_mask_ = 0;
            return false;
        }
        ArmIdleTimer();
        return true;
    }

    // Idempotent teardown: cancels timer, removes fd from epoll, closes socket, unsubscribes stream.
    void Shutdown() {
        if (state_ == ConnState::Closing) {
            return;
        }
        state_ = ConnState::Closing;
        CancelIdleTimer();

        if (fd_ >= 0) {
            const int closing_fd = fd_;
            fd_ = -1;
            epoll_mask_ = 0;
            server_.loop_.DelFd(closing_fd);
            ::close(closing_fd);
        }

        if (subscribed_) {
            subscribed_ = false;
            server_.stream_manager_.Unsubscribe(device_id_, this);
        }

        send_queue_.clear();
        front_offset_ = 0;
        queued_bytes_ = 0;
    }

    void OnStreamReady() override {
        if (state_ == ConnState::Closing) {
            return;
        }
    }

    void OnVideoConfig(const VideoConfig& cfg) override {
        if (state_ == ConnState::Closing) {
            return;
        }
        if (cfg.video_codec != VideoCodec::H264) {
            if (subscribed_) {
                subscribed_ = false;
                server_.stream_manager_.Unsubscribe(device_id_, this);
            }
            if (!stream_headers_sent_) {
                std::string body = "Unsupported Media Type\n";
                if (cfg.video_codec == VideoCodec::H265) {
                    if (server_.config_.rtsp_port > 0) {
                        const std::string_view host =
                            (!server_.config_.public_ip.empty() &&
                             server_.config_.public_ip != "0.0.0.0")
                                ? std::string_view(server_.config_.public_ip)
                                : std::string_view("127.0.0.1");
                        body = "H.265 (HEVC) is not supported over HTTP-FLV; use RTSP: rtsp://";
                        body.append(host.data(), host.size());
                        body.push_back(':');
                        body.append(std::to_string(server_.config_.rtsp_port));
                        body.append("/live/");
                        body.append(device_id_);
                        body.push_back('\n');
                    } else {
                        body = "H.265 (HEVC) is not supported over HTTP-FLV (RTSP disabled)\n";
                    }
                }
                SendStaticAndClose(415, "text/plain", body);
            } else {
                server_.CloseSession(fd_);
            }
            return;
        }
        if (!stream_headers_sent_) {
            state_ = ConnState::Streaming;
            stream_headers_sent_ = true;
            audio_enabled_in_stream_ = (enable_audio_ && cfg.audio_codec != AudioCodec::None);
            std::vector<uint8_t> initial = StringToBytes(BuildFlvStreamResponseHeaders(chunked_));
            const auto flv_hdr = BuildFlvHeader(audio_enabled_in_stream_);
            const auto framed_hdr = chunked_ ? WrapHttpChunk(flv_hdr) : flv_hdr;
            initial.insert(initial.end(), framed_hdr.begin(), framed_hdr.end());
            if (!EnqueueBytes(std::move(initial), true)) {
                return;
            }
        }
        OnSequenceHeader(cfg.sps, cfg.pps);
    }

    void OnSequenceHeader(const std::vector<uint8_t>& sps,
                          const std::vector<uint8_t>& pps) override {
        if (state_ == ConnState::Closing || !stream_headers_sent_) {
            return;
        }
        // First sequence header uses dts=0; mid-stream SPS/PPS update preserves current sink timeline.
        const uint32_t dts_ms = ts_normalizer_.has_base() ? ts_normalizer_.last_dts_ms() : 0u;
        const auto tag = BuildAvcSequenceHeaderTag(sps, pps, dts_ms);
        if (tag.empty()) {
            return;
        }
        (void)EnqueueBytes(chunked_ ? WrapHttpChunk(tag) : tag, true);
    }

    void OnVideoFrame(const MediaFramePtr& frame) override {
        if (state_ == ConnState::Closing || !stream_headers_sent_ || !frame ||
            frame->codec != VideoCodec::H264) {
            return;
        }
        const auto ts = ts_normalizer_.Normalize(frame->pts_ms, frame->dts_ms);
        uint8_t prev_tag_size[4];
        auto flv_prefix = BuildAvcVideoTagPrefix(
            frame->is_keyframe, ts.dts_ms, ts.cts_ms, frame->avcc_payload.size(), prev_tag_size);
        if (flv_prefix.empty()) {
            return;
        }

        // Zero-copy hot path: share immutable MediaFrame::avcc_payload across all viewers.
        SendItem item;
        const size_t total_tag_len = flv_prefix.size() + frame->avcc_payload.size() + 4u;
        if (chunked_) {
            char chunk_hdr[32];
            const int hdr_len = std::snprintf(chunk_hdr, sizeof(chunk_hdr), "%zx\r\n", total_tag_len);
            if (hdr_len <= 0) {
                return;
            }
            item.prefix.reserve(static_cast<size_t>(hdr_len) + flv_prefix.size());
            item.prefix.insert(item.prefix.end(), chunk_hdr, chunk_hdr + hdr_len);
            item.prefix.insert(item.prefix.end(), flv_prefix.begin(), flv_prefix.end());
            std::memcpy(item.suffix, prev_tag_size, 4u);
            item.suffix[4] = static_cast<uint8_t>('\r');
            item.suffix[5] = static_cast<uint8_t>('\n');
            item.suffix_len = 6u;
        } else {
            item.prefix = std::move(flv_prefix);
            std::memcpy(item.suffix, prev_tag_size, 4u);
            item.suffix_len = 4u;
        }
        item.frame = frame;
        (void)EnqueueItem(std::move(item), true);
    }

    void OnAudioFrame(const AudioFramePtr& frame) override {
        if (state_ == ConnState::Closing || !stream_headers_sent_ ||
            !audio_enabled_in_stream_ || !ts_normalizer_.has_base() || !frame) {
            return;
        }
        const uint32_t dts_ms = ts_normalizer_.NormalizeAudio(frame->pts_ms);
        const auto tag = BuildG711AudioTag(
            frame->codec, dts_ms, frame->payload.data(), frame->payload.size());
        if (tag.empty()) {
            return;
        }
        (void)EnqueueBytes(chunked_ ? WrapHttpChunk(tag) : tag, true);
    }

    void OnStreamError(int http_status, const char* reason) override {
        if (state_ == ConnState::Closing) {
            return;
        }
        subscribed_ = false;
        if (!stream_headers_sent_) {
            const int status = (http_status >= 400 && http_status <= 599) ? http_status : 502;
            const std::string body = (reason != nullptr && reason[0] != '\0')
                                         ? (std::string(reason) + "\n")
                                         : (std::string(ReasonPhraseForStatus(status)) + "\n");
            SendStaticAndClose(status, "text/plain", body);
            return;
        }
        server_.CloseSession(fd_);
    }

private:
    enum class ConnState {
        ReadingRequest,
        WritingResponse,
        PendingStream,
        Streaming,
        Closing
    };

    struct SendItem {
        std::vector<uint8_t> prefix;
        MediaFramePtr frame;
        uint8_t suffix[6]{};
        uint8_t suffix_len{0};

        size_t TotalSize() const {
            return prefix.size() + (frame ? frame->avcc_payload.size() : 0u) + suffix_len;
        }
    };

    void ArmIdleTimer() {
        CancelIdleTimer();
        if (server_.config_.request_header_timeout_ms > 0) {
            idle_timer_id_ = server_.loop_.RunAfter(
                server_.config_.request_header_timeout_ms,
                [this]() { OnIdleTimeout(); });
        }
    }

    void CancelIdleTimer() {
        if (idle_timer_id_ != 0) {
            server_.loop_.CancelTimer(idle_timer_id_);
            idle_timer_id_ = 0;
        }
    }

    void OnIdleTimeout() {
        idle_timer_id_ = 0;
        // PendingStream and Streaming are exempt from the idle request/response timer.
        if (state_ != ConnState::ReadingRequest && state_ != ConnState::WritingResponse) {
            return;
        }
        const auto reason = (state_ == ConnState::ReadingRequest)
                                ? HttpServer::CloseReason::HeaderTimeout
                                : HttpServer::CloseReason::Normal;
        server_.CloseSession(fd_, reason);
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

        if ((events & (EPOLLIN | EPOLLRDHUP)) != 0) {
            if (!OnReadable(events)) {
                return; // Session closed and destroyed.
            }
        }

        if ((events & EPOLLOUT) != 0) {
            OnWritable();
        }
    }

    // Returns false if this session has been closed/destroyed.
    bool OnReadable(uint32_t events) {
        if (state_ == ConnState::ReadingRequest) {
            char buf[2048];
            bool peer_eof = false;
            const size_t max_buf = server_.config_.max_request_header_bytes + 1u;
            while (recv_buf_.size() < max_buf) {
                const size_t to_read = std::min(sizeof(buf), max_buf - recv_buf_.size());
                const ssize_t n = ::recv(fd_, buf, to_read, 0);
                if (n > 0) {
                    recv_buf_.append(buf, static_cast<size_t>(n));
                } else if (n == 0) {
                    // Peer may have half-closed (shutdown(SHUT_WR)) right after sending a full request.
                    peer_eof = true;
                    break;
                } else {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    server_.CloseSession(fd_);
                    return false;
                }
            }

            HttpRequest req;
            size_t consumed = 0;
            const HttpParseStatus status = ParseHttpRequest(
                recv_buf_, req, consumed, server_.config_.max_request_header_bytes);

            if (status == HttpParseStatus::Incomplete) {
                if (peer_eof || (events & EPOLLRDHUP) != 0) {
                    server_.CloseSession(fd_);
                    return false;
                }
                return true;
            }

            CancelIdleTimer();
            recv_buf_.clear();
            recv_buf_.shrink_to_fit();

            if (status == HttpParseStatus::TooLarge) {
                SendStaticAndClose(431, "text/plain", "Request Header Fields Too Large\n");
                return true;
            }
            if (status == HttpParseStatus::Invalid) {
                SendStaticAndClose(400, "text/plain", "Bad Request\n");
                return true;
            }

            return HandleRequest(req);
        }

        if (state_ == ConnState::WritingResponse) {
            return true;
        }

        // PendingStream / Streaming: detect client FIN/RST immediately so last viewer triggers CANCEL/IdleWait.
        char drain[1024];
        size_t drained = 0;
        while (drained < 4096u) {
            const ssize_t n = ::recv(fd_, drain, sizeof(drain), 0);
            if (n > 0) {
                drained += static_cast<size_t>(n);
                continue;
            }
            if (n == 0) {
                server_.CloseSession(fd_);
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            server_.CloseSession(fd_);
            return false;
        }
        if ((events & EPOLLRDHUP) != 0) {
            server_.CloseSession(fd_);
            return false;
        }
        return true;
    }

    // Returns false if this session has been closed/destroyed during Subscribe.
    bool HandleRequest(const HttpRequest& req) {
        chunked_ = (req.version == "HTTP/1.1");
        const HttpRoute route = RouteHttpRequest(req);
        switch (route.kind) {
            case HttpRouteKind::OptionsPreflight:
                SendRawAndClose(BuildCorsPreflightResponse());
                return true;
            case HttpRouteKind::MethodNotAllowed:
                SendStaticAndClose(405, "text/plain", "Method Not Allowed\n",
                                   {{"Allow", "GET, OPTIONS"}});
                return true;
            case HttpRouteKind::BadRequest:
                SendStaticAndClose(400, "text/plain", "Bad Request\n");
                return true;
            case HttpRouteKind::NotFound:
                SendStaticAndClose(404, "text/plain", "Not Found\n");
                return true;
            case HttpRouteKind::ApiStreams: {
                const std::string json = BuildStreamsJson(
                    server_.device_manager_.ListDevices(),
                    server_.stream_manager_.ListStreams());
                SendStaticAndClose(200, "application/json", json);
                return true;
            }
            case HttpRouteKind::IndexHtml:
                SendStaticAndClose(200, "text/html; charset=utf-8", server_.cached_index_html_);
                return true;
            case HttpRouteKind::LiveFlv: {
                const int my_fd = fd_;
                HttpServer& server = server_;
                state_ = ConnState::PendingStream;
                device_id_ = route.device_id;
                enable_audio_ = route.enable_audio;
                audio_enabled_in_stream_ = false;
                subscribed_ = true;
                (void)server.stream_manager_.Subscribe(device_id_, this, route.transport_override);
                // Subscribe may synchronously invoke OnStreamError or trigger slow-client CloseSession.
                return server.HasSession(my_fd);
            }
        }
        return true;
    }

    void SendStaticAndClose(
        int status_code,
        std::string_view content_type,
        std::string_view body,
        const std::vector<std::pair<std::string, std::string>>& extra_headers = {}) {
        SendRawAndClose(BuildHttpResponse(
            status_code, ReasonPhraseForStatus(status_code), content_type, body, extra_headers));
    }

    void SendRawAndClose(std::string_view raw) {
        if (state_ == ConnState::Closing) {
            return;
        }
        state_ = ConnState::WritingResponse;
        close_after_flush_ = true;
        // Stop listening for peer read-half EOF so half-closed clients (shutdown(SHUT_WR)) still receive responses.
        UpdateEpollMask(EPOLLOUT);
        ArmIdleTimer();
        (void)EnqueueBytes(StringToBytes(raw), false);
    }

    bool EnqueueBytes(std::vector<uint8_t> bytes, bool enforce_slow_limit) {
        if (bytes.empty()) {
            return state_ != ConnState::Closing;
        }
        SendItem item;
        item.prefix = std::move(bytes);
        return EnqueueItem(std::move(item), enforce_slow_limit);
    }

    // Returns false if the session was closed due to slow-client backpressure limit.
    bool EnqueueItem(SendItem item, bool enforce_slow_limit) {
        const size_t item_size = item.TotalSize();
        if (state_ == ConnState::Closing || item_size == 0) {
            return state_ != ConnState::Closing;
        }
        if (enforce_slow_limit &&
            queued_bytes_ + item_size > server_.config_.slow_client_max_bytes) {
            server_.CloseSession(fd_, HttpServer::CloseReason::SlowClient);
            return false;
        }
        queued_bytes_ += item_size;
        send_queue_.push_back(std::move(item));
        const uint32_t desired = (state_ == ConnState::WritingResponse)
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
            const SendItem& front = send_queue_.front();
            const size_t prefix_len = front.prefix.size();
            const size_t frame_len = front.frame ? front.frame->avcc_payload.size() : 0u;
            const size_t total_len = prefix_len + frame_len + front.suffix_len;

            const uint8_t* ptr = nullptr;
            size_t seg_rem = 0;
            if (front_offset_ < prefix_len) {
                ptr = front.prefix.data() + front_offset_;
                seg_rem = prefix_len - front_offset_;
            } else if (front_offset_ < prefix_len + frame_len) {
                const size_t off = front_offset_ - prefix_len;
                ptr = front.frame->avcc_payload.data() + off;
                seg_rem = frame_len - off;
            } else {
                const size_t off = front_offset_ - prefix_len - frame_len;
                ptr = front.suffix + off;
                seg_rem = front.suffix_len - off;
            }

            const size_t to_send = std::min(seg_rem, budget - sent_this_tick);
            const ssize_t n = ::send(fd_, ptr, to_send, MSG_NOSIGNAL);
            if (n > 0) {
                const auto sent = static_cast<size_t>(n);
                front_offset_ += sent;
                queued_bytes_ -= sent;
                sent_this_tick += sent;
                if (front_offset_ == total_len) {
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

    HttpServer& server_;
    int fd_{-1};
    ConnState state_{ConnState::ReadingRequest};
    uint32_t epoll_mask_{0};
    std::string recv_buf_;
    std::string device_id_;
    bool chunked_{true};
    bool enable_audio_{false};
    bool audio_enabled_in_stream_{false};
    bool subscribed_{false};
    bool stream_headers_sent_{false};
    bool close_after_flush_{false};
    TimerId idle_timer_id_{0};
    FlvTimestampNormalizer ts_normalizer_;
    std::deque<SendItem> send_queue_;
    size_t front_offset_{0};
    size_t queued_bytes_{0};
};

HttpServer::HttpServer(EventLoop& loop,
                       StreamManager& stream_manager,
                       const DeviceManager& device_manager,
                       HttpServerConfig config)
    : loop_(loop),
      stream_manager_(stream_manager),
      device_manager_(device_manager),
      config_(std::move(config)) {}

HttpServer::~HttpServer() {
    Stop();
}

bool HttpServer::Start() {
    if (listen_fd_ >= 0) {
        return true;
    }

    cached_index_html_ = LoadIndexHtmlFromDisk();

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

void HttpServer::Stop() {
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

void HttpServer::OnListenReadable() {
    const size_t budget = (config_.max_accepts_per_tick > 0) ? config_.max_accepts_per_tick : 64u;
    for (size_t accepted = 0; accepted < budget; ++accepted) {
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        int client_fd = ::accept4(
            listen_fd_, reinterpret_cast<sockaddr*>(&peer), &peer_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break; // EAGAIN / EWOULDBLOCK or transient error
        }

        if (config_.max_connections > 0 && sessions_.size() >= config_.max_connections) {
            ++rejected_connections_;
            ::close(client_fd);
            continue;
        }

        int nodelay = 1;
        (void)::setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        auto session = std::make_unique<HttpFlvSession>(*this, client_fd);
        HttpFlvSession* raw = session.get();
        sessions_.emplace(client_fd, std::move(session));
        if (!raw->Start()) {
            CloseSession(client_fd);
        }
    }
}

void HttpServer::CloseSession(int fd, CloseReason reason) {
    auto it = sessions_.find(fd);
    if (it == sessions_.end()) {
        return;
    }
    if (reason == CloseReason::SlowClient) {
        ++slow_client_disconnects_;
    } else if (reason == CloseReason::HeaderTimeout) {
        ++header_timeout_disconnects_;
    }
    std::unique_ptr<HttpFlvSession> owned = std::move(it->second);
    sessions_.erase(it);
    if (owned) {
        owned->Shutdown();
    }
}

bool HttpServer::HasSession(int fd) const {
    return sessions_.find(fd) != sessions_.end();
}

std::string HttpServer::LoadIndexHtmlFromDisk() const {
    if (!config_.index_html_path.empty()) {
        std::ifstream ifs(config_.index_html_path, std::ios::in | std::ios::binary);
        if (ifs.is_open()) {
            std::string content(kMaxIndexHtmlBytes + 1u, '\0');
            ifs.read(content.data(), static_cast<std::streamsize>(content.size()));
            const auto n = static_cast<size_t>(ifs.gcount());
            if (n > 0 && n <= kMaxIndexHtmlBytes) {
                content.resize(n);
                return content;
            }
        }
    }
    return std::string(kFallbackIndexHtml);
}

} // namespace gb28181
