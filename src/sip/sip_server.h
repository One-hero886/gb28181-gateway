#pragma once

#include "reactor/event_loop.h"
#include "sip/device_manager.h"
#include "sip/sip_message.h"

#include <cstddef>
#include <cstdint>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gb28181 {

struct SipServerConfig {
    std::string bind_ip{"0.0.0.0"};
    uint16_t bind_port{5060}; // 0 binds an ephemeral port
    std::string realm{"3402000000"};
    std::string password; // Empty skips Digest auth
    uint64_t keepalive_timeout_ms{90000};
    uint64_t nonce_ttl_ms{30000};
    uint64_t timeout_check_interval_ms{1000};
    uint32_t max_register_expires_sec{kMaxRegisterExpiresSec};
    size_t max_packets_per_tick{256};
};

class SipServer {
public:
    SipServer(EventLoop& loop,
              SipServerConfig config,
              DeviceManager::OfflineCallback on_device_offline = nullptr);
    ~SipServer();

    SipServer(const SipServer&) = delete;
    SipServer& operator=(const SipServer&) = delete;
    SipServer(SipServer&&) = delete;
    SipServer& operator=(SipServer&&) = delete;

    bool Start();
    void Stop();

    bool SendRaw(const std::string& peer_ip, uint16_t peer_port, std::string_view data);

    int fd() const { return fd_; }
    uint16_t local_port() const { return local_port_; }
    uint64_t bad_packets() const { return bad_packets_; }
    const DeviceManager& device_manager() const { return device_manager_; }

private:
    void OnReadable();
    bool SendRaw(const sockaddr_in& peer, std::string_view data);
    void SendResponse(const sockaddr_in& peer,
                      const SipMessage& req,
                      int status_code,
                      std::string_view reason,
                      const std::vector<std::pair<std::string, std::string>>& extra_headers = {});
    void HandleDatagram(const char* data,
                        size_t len,
                        const sockaddr_in& peer,
                        const std::string& peer_ip,
                        uint16_t peer_port);
    void HandleRegister(const SipMessage& msg,
                        const sockaddr_in& peer,
                        const std::string& peer_ip,
                        uint16_t peer_port);
    void HandleMessage(const SipMessage& msg,
                       const sockaddr_in& peer,
                       const std::string& peer_ip,
                       uint16_t peer_port);
    std::string NextToTag();

    EventLoop& loop_;
    SipServerConfig config_;
    DeviceManager device_manager_;
    std::vector<char> recv_buf_;
    int fd_{-1};
    uint16_t local_port_{0};
    TimerId timeout_timer_id_{0};
    uint64_t bad_packets_{0};
    uint64_t to_tag_seq_{1};
    bool* destroyed_flag_{nullptr};
};

} // namespace gb28181
