#pragma once

#include "sip/catalog.h"
#include "sip/sip_message.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gb28181 {

struct DeviceSession {
    std::string device_id;
    std::string peer_ip;
    uint16_t peer_port{0};
    uint64_t last_seen_ms{0};
    uint64_t register_expires_at_ms{0};
    bool has_catalog{false};
    std::vector<ChannelInfo> channels;
};

struct ResolvedChannel {
    std::string channel_id;
    std::string parent_device_id;
    std::string peer_ip;
    uint16_t peer_port{0};
    bool online{false};
};

struct DeviceManagerConfig {
    std::string realm{"3402000000"};
    std::string password; // Empty string skips Digest auth
    uint64_t keepalive_timeout_ms{90000};
    uint64_t nonce_ttl_ms{30000};
    uint32_t max_register_expires_sec{kMaxRegisterExpiresSec};
    size_t max_pending_nonces{4096};
};

struct RegisterResult {
    int status_code{400};        // 200 / 401 / 400 / 500
    std::string challenge_nonce; // Set when status_code == 401
    uint32_t granted_expires{0}; // Set when status_code == 200 (0 for deregister, <= 3600)
    bool unregistered{false};    // True when Expires=0 removed an online device
    bool superseded{false};      // True when re-REGISTER replaced an online device's peer_ip:port
};

class DeviceManager {
public:
    using OfflineCallback = std::function<void(const std::string& device_id)>;

    explicit DeviceManager(DeviceManagerConfig config, OfflineCallback on_device_offline = nullptr);
    ~DeviceManager();

    DeviceManager(const DeviceManager&) = delete;
    DeviceManager& operator=(const DeviceManager&) = delete;
    DeviceManager(DeviceManager&&) = delete;
    DeviceManager& operator=(DeviceManager&&) = delete;

    RegisterResult HandleRegister(const std::string& device_id,
                                  const std::string& peer_ip,
                                  uint16_t peer_port,
                                  std::optional<std::string_view> auth_header,
                                  uint32_t requested_expires_sec,
                                  uint64_t now_ms,
                                  std::string_view request_uri = "");

    // Renews last_seen_ms only if device is online, peer matches current session, and lease not expired.
    bool HandleKeepalive(const std::string& device_id,
                         const std::string& peer_ip,
                         uint16_t peer_port,
                         uint64_t now_ms);

    // Purges expired nonces and marks devices offline on earlier of keepalive_timeout_ms or register_expires_at_ms.
    void CheckTimeouts(uint64_t now_ms);

    // Atomically updates channels owned by an online device (capped at kMaxChannelsPerDevice).
    // On cross-device channel_id collision (including active v1 IPCs), keeps the first-registered owner and logs a warning.
    // Returns channel_ids that transitioned from playable/ON to OFF or removed (so caller can tear down active streams).
    std::vector<std::string> UpdateDeviceChannels(const std::string& device_id, std::vector<ChannelInfo> channels);

    // Resolves a playable 20-digit channel_id to its parent device.
    // Falls back to v1 single-channel device when the device is online and has not reported a Catalog.
    std::optional<ResolvedChannel> ResolveChannel(const std::string& channel_id) const;

    // Lightweight read-only lookups avoiding copying DeviceSession::channels on hot ticks.
    bool HasDevice(const std::string& device_id) const;
    bool MatchesPeer(const std::string& device_id, std::string_view peer_ip, uint16_t peer_port) const;
    bool FindDevicePeer(const std::string& device_id, std::string& peer_ip_out, uint16_t& peer_port_out) const;
    std::vector<std::string> ListDeviceIds() const;

    std::optional<DeviceSession> FindDevice(const std::string& device_id) const;
    std::vector<DeviceSession> ListDevices() const;
    size_t OnlineCount() const;
    size_t PendingNonceCount() const;
    const DeviceManagerConfig& config() const { return config_; }

private:
    struct PendingChallenge {
        std::string device_id;
        uint64_t issued_at_ms{0};
    };

    RegisterResult MakeChallengeResult(const std::string& device_id, uint64_t now_ms);
    void PurgeExpiredNonces(uint64_t now_ms);
    void EraseDeviceChannelIndex(const std::string& device_id);
    void NotifyOffline(const std::vector<std::string>& device_ids);

    DeviceManagerConfig config_;
    OfflineCallback on_device_offline_;
    std::unordered_map<std::string, DeviceSession> devices_;
    std::unordered_map<std::string, std::string> channel_to_device_;
    // Keyed by nonce (not device_id) so UDP retransmits/spoofs cannot clobber in-flight nonces.
    std::unordered_map<std::string, PendingChallenge> pending_nonces_;
    // FIFO insertion order for amortized O(1) expiry & capacity eviction under flood.
    std::deque<std::pair<uint64_t, std::string>> nonce_order_;
    bool* destroyed_flag_{nullptr};
};

} // namespace gb28181
