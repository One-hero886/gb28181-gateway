#include "app/gateway_app.h"

#include <cstdio>
#include <string_view>

namespace gb28181 {

bool ParseGatewayCliArgs(int argc,
                         char** argv,
                         std::string& config_path,
                         bool& show_help,
                         std::string& err) {
    config_path = "gateway.toml";
    show_help = false;
    err.clear();

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            show_help = true;
            return true;
        }
        if (arg == "-c" || arg == "--config") {
            if (i + 1 >= argc) {
                err = "missing path after " + std::string(arg);
                return false;
            }
            config_path = argv[++i];
            continue;
        }
        constexpr std::string_view kPrefix = "--config=";
        if (arg.size() > kPrefix.size() && arg.substr(0, kPrefix.size()) == kPrefix) {
            config_path.assign(arg.substr(kPrefix.size()));
            continue;
        }
        err = "unknown argument: " + std::string(arg);
        return false;
    }

    if (config_path.empty()) {
        err = "config path must not be empty";
        return false;
    }
    return true;
}

GatewayApp::GatewayApp(EventLoop& loop, GatewayConfig config)
    : loop_(loop), config_(std::move(config)) {}

GatewayApp::~GatewayApp() {
    Stop();
}

bool GatewayApp::Start(std::string* err) {
    if (started_) return true;

    if (config_.rtp_port_min == 0 || config_.rtp_port_min > config_.rtp_port_max) {
        if (err) *err = "invalid rtp port range";
        return false;
    }

    port_pool_ = std::make_unique<PortPool>(config_.rtp_port_min, config_.rtp_port_max);
    if (port_pool_->FreeCount() == 0) {
        if (err) *err = "rtp port pool contains no even ports";
        Stop();
        return false;
    }

    SipServerConfig sip_cfg;
    sip_cfg.bind_ip = config_.sip_ip;
    sip_cfg.bind_port = config_.sip_port;
    sip_cfg.realm = config_.sip_domain;
    sip_cfg.server_id = config_.sip_id;
    sip_cfg.public_ip = config_.public_ip;
    sip_cfg.password = config_.password;
    sip_cfg.keepalive_timeout_ms = config_.keepalive_timeout_ms;
    sip_cfg.nonce_ttl_ms = config_.nonce_ttl_ms;
    sip_cfg.catalog_refresh_ms = config_.catalog_refresh_ms;

    sip_server_ = std::make_unique<SipServer>(loop_, sip_cfg);
    if (!sip_server_->Start()) {
        if (err) {
            *err = "failed to bind SIP UDP " + config_.sip_ip + ":" +
                   std::to_string(config_.sip_port);
        }
        Stop();
        return false;
    }

    StreamManagerConfig sm_cfg;
    sm_cfg.invite_timeout_ms = config_.invite_timeout_ms;
    sm_cfg.upstream_timeout_ms = config_.upstream_timeout_ms;
    sm_cfg.idle_timeout_ms = config_.idle_timeout_ms;
    sm_cfg.rtp_reorder_window = config_.rtp_reorder_window;
    sm_cfg.rtp_reorder_timeout_ms = config_.rtp_reorder_timeout_ms;
    sm_cfg.default_transport = config_.rtp_transport;

    stream_manager_ = std::make_unique<StreamManager>(loop_, *sip_server_, *port_pool_, sm_cfg);

    HttpServerConfig http_cfg;
    http_cfg.bind_ip = config_.sip_ip;
    http_cfg.bind_port = config_.http_port;
    http_cfg.public_ip = config_.public_ip;
    http_cfg.rtsp_port = config_.rtsp_port;
    http_cfg.slow_client_max_bytes = config_.slow_client_max_bytes;

    http_server_ = std::make_unique<HttpServer>(
        loop_, *stream_manager_, sip_server_->device_manager(), http_cfg);
    if (!http_server_->Start()) {
        if (err) {
            *err = "failed to bind HTTP TCP " + http_cfg.bind_ip + ":" +
                   std::to_string(config_.http_port);
        }
        Stop();
        return false;
    }

    if (config_.rtsp_port > 0) {
        RtspServerConfig rtsp_cfg;
        rtsp_cfg.bind_ip = config_.sip_ip;
        rtsp_cfg.bind_port = config_.rtsp_port;
        rtsp_cfg.public_ip = config_.public_ip;
        rtsp_cfg.slow_client_max_bytes = config_.slow_client_max_bytes;
        rtsp_cfg.udp_session_timeout_ms = config_.rtsp_udp_session_timeout_ms;

        rtsp_server_ = std::make_unique<RtspServer>(loop_, *stream_manager_, rtsp_cfg);
        if (!rtsp_server_->Start()) {
            if (err) {
                *err = "failed to bind RTSP TCP " + rtsp_cfg.bind_ip + ":" +
                       std::to_string(config_.rtsp_port);
            }
            Stop();
            return false;
        }
    }

    started_ = true;
    std::fprintf(stderr,
                 "level=info event=gateway_started sip_ip=%s sip_port=%u http_port=%u rtsp_port=%u "
                 "rtp_transport=%s rtp_port_min=%u rtp_port_max=%u rtp_ports=%zu\n",
                 config_.sip_ip.c_str(),
                 static_cast<unsigned>(sip_server_->local_port()),
                 static_cast<unsigned>(http_server_->local_port()),
                 static_cast<unsigned>(rtsp_server_ ? rtsp_server_->local_port() : 0),
                 RtpTransportModeName(config_.rtp_transport),
                 static_cast<unsigned>(config_.rtp_port_min),
                 static_cast<unsigned>(config_.rtp_port_max),
                 port_pool_->FreeCount());
    std::fflush(stderr);
    return true;
}

void GatewayApp::Stop() {
    if (http_server_) {
        http_server_->Stop();
        http_server_.reset();
    }
    if (rtsp_server_) {
        rtsp_server_->Stop();
        rtsp_server_.reset();
    }
    if (stream_manager_) {
        stream_manager_.reset();
    }
    if (sip_server_) {
        sip_server_->Stop();
        sip_server_.reset();
    }
    port_pool_.reset();
    if (started_) {
        started_ = false;
        std::fprintf(stderr, "level=info event=gateway_stopped\n");
        std::fflush(stderr);
    }
}

uint16_t GatewayApp::sip_port() const {
    return sip_server_ ? sip_server_->local_port() : 0;
}

uint16_t GatewayApp::http_port() const {
    return http_server_ ? http_server_->local_port() : 0;
}

uint16_t GatewayApp::rtsp_port() const {
    return rtsp_server_ ? rtsp_server_->local_port() : 0;
}

size_t GatewayApp::available_rtp_ports() const {
    return port_pool_ ? port_pool_->FreeCount() : 0;
}

size_t GatewayApp::active_stream_count() const {
    return stream_manager_ ? stream_manager_->ActiveStreamCount() : 0;
}

} // namespace gb28181
