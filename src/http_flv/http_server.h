#pragma once

#include "http_flv/http_codec.h"
#include "media/stream_manager.h"
#include "reactor/event_loop.h"
#include "sip/device_manager.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

namespace gb28181 {

struct HttpServerConfig {
    std::string bind_ip{"0.0.0.0"};
    uint16_t bind_port{8080}; // 0 binds an ephemeral port
    std::string public_ip{"127.0.0.1"};
    uint16_t rtsp_port{8554}; // 0 indicates RTSP disabled
    size_t slow_client_max_bytes{4 * 1024 * 1024};
    size_t max_write_bytes_per_tick{256 * 1024};
    size_t max_accepts_per_tick{64};
    size_t max_connections{512};
    size_t max_request_header_bytes{kDefaultMaxHttpHeaderBytes};
    uint64_t request_header_timeout_ms{10000};
    std::string index_html_path{"web/index.html"};
};

class HttpFlvSession;

class HttpServer {
public:
    HttpServer(EventLoop& loop,
               StreamManager& stream_manager,
               const DeviceManager& device_manager,
               HttpServerConfig config = HttpServerConfig{});
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;
    HttpServer(HttpServer&&) = delete;
    HttpServer& operator=(HttpServer&&) = delete;

    bool Start();
    void Stop();

    uint16_t local_port() const { return local_port_; }
    size_t active_connection_count() const { return sessions_.size(); }
    uint64_t slow_client_disconnects() const { return slow_client_disconnects_; }
    uint64_t header_timeout_disconnects() const { return header_timeout_disconnects_; }
    uint64_t rejected_connections() const { return rejected_connections_; }

private:
    friend class HttpFlvSession;

    enum class CloseReason {
        Normal,
        SlowClient,
        HeaderTimeout
    };

    void OnListenReadable();
    void CloseSession(int fd, CloseReason reason = CloseReason::Normal);
    bool HasSession(int fd) const;
    std::string LoadIndexHtmlFromDisk() const;

    EventLoop& loop_;
    StreamManager& stream_manager_;
    const DeviceManager& device_manager_;
    HttpServerConfig config_;

    int listen_fd_{-1};
    uint16_t local_port_{0};
    std::string cached_index_html_;
    std::unordered_map<int, std::unique_ptr<HttpFlvSession>> sessions_;
    uint64_t slow_client_disconnects_{0};
    uint64_t header_timeout_disconnects_{0};
    uint64_t rejected_connections_{0};
};

} // namespace gb28181
