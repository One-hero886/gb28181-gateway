#include "sip/device_manager.h"

#include "sip/sip_auth.h"

#include <algorithm>

namespace gb28181 {

DeviceManager::DeviceManager(DeviceManagerConfig config, OfflineCallback on_device_offline)
    : config_(std::move(config)), on_device_offline_(std::move(on_device_offline)) {}

DeviceManager::~DeviceManager() {
    if (destroyed_flag_ != nullptr) {
        *destroyed_flag_ = true;
    }
}

RegisterResult DeviceManager::HandleRegister(const std::string& device_id,
                                             const std::string& peer_ip,
                                             uint16_t peer_port,
                                             std::optional<std::string_view> auth_header,
                                             uint32_t requested_expires_sec,
                                             uint64_t now_ms,
                                             std::string_view request_uri) {
    if (!IsValidDeviceId(device_id)) {
        return RegisterResult{400, "", 0, false};
    }

    if (!config_.password.empty()) {
        if (!auth_header.has_value()) {
            return MakeChallengeResult(device_id, now_ms);
        }

        DigestAuthParams auth;
        if (!ParseAuthorizationHeader(*auth_header, auth)) {
            return MakeChallengeResult(device_id, now_ms);
        }

        auto it = pending_nonces_.find(auth.nonce);
        const bool nonce_valid =
            (it != pending_nonces_.end()) &&
            (it->second.device_id == device_id) &&
            (now_ms >= it->second.issued_at_ms) &&
            ((now_ms - it->second.issued_at_ms) < config_.nonce_ttl_ms);

        if (!nonce_valid) {
            if (it != pending_nonces_.end() && it->second.device_id == device_id &&
                now_ms >= it->second.issued_at_ms &&
                (now_ms - it->second.issued_at_ms) >= config_.nonce_ttl_ms) {
                pending_nonces_.erase(it);
            }
            return MakeChallengeResult(device_id, now_ms);
        }

        const bool auth_ok = VerifyDigestAuth(
            auth, config_.realm, auth.nonce, config_.password, "REGISTER", request_uri);

        // Single-use nonce: consume on success and on failed attempt against that issued nonce.
        pending_nonces_.erase(it);
        if (!auth_ok) {
            return MakeChallengeResult(device_id, now_ms);
        }
    }

    if (requested_expires_sec == 0) {
        RegisterResult res{200, "", 0, false};
        if (devices_.erase(device_id) > 0) {
            res.unregistered = true;
            NotifyOffline({device_id});
        }
        return res;
    }

    const uint32_t granted = std::min(requested_expires_sec, config_.max_register_expires_sec);
    bool superseded = false;
    auto existing = devices_.find(device_id);
    if (existing != devices_.end() &&
        (existing->second.peer_ip != peer_ip || existing->second.peer_port != peer_port)) {
        superseded = true;
    }

    DeviceSession session;
    session.device_id = device_id;
    session.peer_ip = peer_ip;
    session.peer_port = peer_port;
    session.last_seen_ms = now_ms;
    session.register_expires_at_ms = now_ms + static_cast<uint64_t>(granted) * 1000ULL;
    devices_[device_id] = std::move(session);

    return RegisterResult{200, "", granted, false, superseded};
}

bool DeviceManager::HandleKeepalive(const std::string& device_id,
                                    const std::string& peer_ip,
                                    uint16_t peer_port,
                                    uint64_t now_ms) {
    auto it = devices_.find(device_id);
    if (it == devices_.end()) {
        return false;
    }
    DeviceSession& session = it->second;
    if (session.peer_ip != peer_ip || session.peer_port != peer_port) {
        return false;
    }
    if (now_ms >= session.register_expires_at_ms) {
        return false;
    }
    if (now_ms >= session.last_seen_ms &&
        (now_ms - session.last_seen_ms) >= config_.keepalive_timeout_ms) {
        return false;
    }
    session.last_seen_ms = now_ms;
    return true;
}

void DeviceManager::CheckTimeouts(uint64_t now_ms) {
    PurgeExpiredNonces(now_ms);

    std::vector<std::string> expired_ids;
    for (const auto& kv : devices_) {
        const DeviceSession& s = kv.second;
        const bool keepalive_expired =
            (now_ms >= s.last_seen_ms) && ((now_ms - s.last_seen_ms) >= config_.keepalive_timeout_ms);
        const bool reg_expired = (now_ms >= s.register_expires_at_ms);
        if (keepalive_expired || reg_expired) {
            expired_ids.push_back(kv.first);
        }
    }

    for (const auto& id : expired_ids) {
        devices_.erase(id);
    }

    if (!expired_ids.empty()) {
        NotifyOffline(expired_ids);
    }
}

std::optional<DeviceSession> DeviceManager::FindDevice(const std::string& device_id) const {
    auto it = devices_.find(device_id);
    if (it == devices_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<DeviceSession> DeviceManager::ListDevices() const {
    std::vector<DeviceSession> out;
    out.reserve(devices_.size());
    for (const auto& kv : devices_) {
        out.push_back(kv.second);
    }
    std::sort(out.begin(), out.end(), [](const DeviceSession& a, const DeviceSession& b) {
        return a.device_id < b.device_id;
    });
    return out;
}

size_t DeviceManager::OnlineCount() const {
    return devices_.size();
}

size_t DeviceManager::PendingNonceCount() const {
    return pending_nonces_.size();
}

RegisterResult DeviceManager::MakeChallengeResult(const std::string& device_id, uint64_t now_ms) {
    const std::string nonce = GenerateRandomNonce();
    if (nonce.empty()) {
        return RegisterResult{500, "", 0, false};
    }

    const size_t cap = (config_.max_pending_nonces > 0) ? config_.max_pending_nonces : 1;
    if (pending_nonces_.size() >= cap) {
        PurgeExpiredNonces(now_ms);
        while (pending_nonces_.size() >= cap && !nonce_order_.empty()) {
            const auto& front = nonce_order_.front();
            auto it = pending_nonces_.find(front.second);
            if (it != pending_nonces_.end() && it->second.issued_at_ms == front.first) {
                pending_nonces_.erase(it);
            }
            nonce_order_.pop_front();
        }
    }

    pending_nonces_[nonce] = PendingChallenge{device_id, now_ms};
    nonce_order_.emplace_back(now_ms, nonce);
    // Keep deque bounded against tombstones from consumed nonces.
    while (nonce_order_.size() > cap * 2 && !nonce_order_.empty()) {
        const auto& front = nonce_order_.front();
        auto it = pending_nonces_.find(front.second);
        if (it == pending_nonces_.end() || it->second.issued_at_ms != front.first) {
            nonce_order_.pop_front();
        } else {
            break;
        }
    }

    return RegisterResult{401, nonce, 0, false};
}

void DeviceManager::PurgeExpiredNonces(uint64_t now_ms) {
    while (!nonce_order_.empty()) {
        const auto& front = nonce_order_.front();
        auto it = pending_nonces_.find(front.second);
        if (it == pending_nonces_.end() || it->second.issued_at_ms != front.first) {
            nonce_order_.pop_front();
            continue;
        }
        if (now_ms >= front.first && (now_ms - front.first) >= config_.nonce_ttl_ms) {
            pending_nonces_.erase(it);
            nonce_order_.pop_front();
        } else {
            break; // Monotonic issued_at_ms: remaining entries are newer.
        }
    }
}

void DeviceManager::NotifyOffline(const std::vector<std::string>& device_ids) {
    if (device_ids.empty() || !on_device_offline_) {
        return;
    }

    bool destroyed = false;
    bool* prev_flag = destroyed_flag_;
    destroyed_flag_ = &destroyed;
    OfflineCallback cb = on_device_offline_;

    for (const auto& id : device_ids) {
        cb(id);
        if (destroyed) {
            if (prev_flag != nullptr) {
                *prev_flag = true;
            }
            return;
        }
    }
    destroyed_flag_ = prev_flag;
}

} // namespace gb28181
