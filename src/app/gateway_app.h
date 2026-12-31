#pragma once

#include "common/config.h"
#include "http_flv/http_server.h"
#include "media/stream_manager.h"
#include "reactor/event_loop.h"
#include "rtp/port_pool.h"
#include "rtsp/rtsp_server.h"
#include "sip/sip_server.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace gb28181 {

// Parses CLI arguments for gb28181_gateway (-c/--config <path>, -h/--help).
bool ParseGatewayCliArgs(int argc,
                         char** argv,
                         std::string& config_path,
                         bool& show_help,
                         std::string& err);

// Assembles SipServer, PortPool, StreamManager, and HttpServer on a single EventLoop.
class GatewayApp {
public:
    GatewayApp(EventLoop& loop, GatewayConfig config);
    ~GatewayApp();

    GatewayApp(const GatewayApp&) = delete;
    GatewayApp& operator=(const GatewayApp&) = delete;
    GatewayApp(GatewayApp&&) = delete;
    GatewayApp& operator=(GatewayApp&&) = delete;

    bool Start(std::string* err = nullptr);
    void Stop();

    uint16_t sip_port() const;
    uint16_t http_port() const;
    uint16_t rtsp_port() const;
    size_t available_rtp_ports() const;
    size_t active_stream_count() const;

private:
    EventLoop& loop_;
    GatewayConfig config_;
    bool started_{false};

    std::unique_ptr<PortPool> port_pool_;
    std::unique_ptr<SipServer> sip_server_;
    std::unique_ptr<StreamManager> stream_manager_;
    std::unique_ptr<HttpServer> http_server_;
    std::unique_ptr<RtspServer> rtsp_server_;
};

} // namespace gb28181
