#pragma once

#include "media/stream_manager.h"
#include "reactor/event_loop.h"
#include "rtsp/rtsp_codec.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

namespace gb28181 {

struct RtspServerConfig {
    std::string bind_ip{"0.0.0.0"};
    uint16_t bind_port{8554}; // 0 binds an ephemeral port
    std::string public_ip{"127.0.0.1"};
    size_t slow_client_max_bytes{4 * 1024 * 1024};
    size_t max_write_bytes_per_tick{256 * 1024};
    size_t max_accepts_per_tick{64};
    size_t max_connections{512};
    size_t max_request_header_bytes{kDefaultMaxRtspHeaderBytes};
    size_t max_request_body_bytes{kDefaultMaxRtspBodyBytes};
    uint64_t idle_setup_timeout_ms{10000};
    uint64_t udp_session_timeout_ms{60000};
    uint64_t rtcp_sr_interval_ms{5000};
};

class RtspSession;

class RtspServer {
public:
    RtspServer(EventLoop& loop,
               StreamManager& stream_manager,
               RtspServerConfig config = RtspServerConfig{});
    ~RtspServer();

    RtspServer(const RtspServer&) = delete;
    RtspServer& operator=(const RtspServer&) = delete;
    RtspServer(RtspServer&&) = delete;
    RtspServer& operator=(RtspServer&&) = delete;

    bool Start();
    void Stop();

    uint16_t local_port() const { return local_port_; }
    size_t active_connection_count() const { return sessions_.size(); }
    uint64_t slow_client_disconnects() const { return slow_client_disconnects_; }
    uint64_t idle_timeout_disconnects() const { return idle_timeout_disconnects_; }
    uint64_t udp_timeout_disconnects() const { return udp_timeout_disconnects_; }
    uint64_t rejected_connections() const { return rejected_connections_; }

private:
    friend class RtspSession;

    enum class CloseReason {
        Normal,
        SlowClient,
        IdleTimeout,
        UdpTimeout
    };

    void OnListenReadable();
    void CloseSession(int fd, CloseReason reason = CloseReason::Normal);
    bool HasSession(int fd) const;
    std::string NextSessionId();
    uint32_t NextSsrc();

    EventLoop& loop_;
    StreamManager& stream_manager_;
    RtspServerConfig config_;

    int listen_fd_{-1};
    uint16_t local_port_{0};
    std::unordered_map<int, std::unique_ptr<RtspSession>> sessions_;
    uint64_t next_session_seq_{1};
    uint32_t next_ssrc_{0x28181001u};
    uint64_t slow_client_disconnects_{0};
    uint64_t idle_timeout_disconnects_{0};
    uint64_t udp_timeout_disconnects_{0};
    uint64_t rejected_connections_{0};
};

} // namespace gb28181
