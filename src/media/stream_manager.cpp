#include "media/stream_manager.h"

#include <algorithm>
#include <utility>

namespace gb28181 {

StreamManager::StreamManager(EventLoop& loop,
                             SipServer& sip_server,
                             PortPool& port_pool,
                             StreamManagerConfig config)
    : loop_(loop),
      sip_server_(sip_server),
      port_pool_(port_pool),
      config_(config) {
    sip_server_.SetOnInviteOk([this](const std::string& call_id, const SipDialog& dialog) {
        OnInviteOk(call_id, dialog);
    });
    sip_server_.SetOnInviteFailed([this](const std::string& call_id, int status_code) {
        OnInviteFailed(call_id, status_code);
    });
    sip_server_.SetOnDialogBye([this](const std::string& call_id) {
        OnDialogBye(call_id);
    });
    sip_server_.SetOnDeviceOffline([this](const std::string& device_id) {
        OnDeviceInvalidated(device_id, "Device Offline");
    });
    sip_server_.SetOnDeviceSuperseded([this](const std::string& device_id) {
        OnDeviceInvalidated(device_id, "Device Superseded");
    });
    sip_server_.SetOnChannelsInvalidated([this](const std::vector<std::string>& channel_ids) {
        OnChannelsInvalidated(channel_ids);
    });
}

StreamManager::~StreamManager() {
    stopping_ = true;
    sip_server_.SetOnInviteOk(nullptr);
    sip_server_.SetOnInviteFailed(nullptr);
    sip_server_.SetOnDialogBye(nullptr);
    sip_server_.SetOnDeviceOffline(nullptr);
    sip_server_.SetOnDeviceSuperseded(nullptr);
    sip_server_.SetOnChannelsInvalidated(nullptr);

    auto local_sessions = std::move(sessions_);
    sessions_.clear();
    call_id_to_channel_.clear();
    for (auto& kv : local_sessions) {
        if (kv.second) {
            kv.second->Close(503, "Gateway Stopping", true);
        }
    }
}

bool StreamManager::Subscribe(const std::string& channel_id,
                              MediaSink* sink,
                              std::optional<RtpTransportMode> transport_override) {
    if (sink == nullptr || stopping_) {
        return false;
    }

    auto existing = sessions_.find(channel_id);
    if (existing != sessions_.end()) {
        // Coalesce cold-start viewers in Inviting, or reuse Streaming / IdleWait without new port/INVITE.
        existing->second->AddSink(sink);
        return true;
    }

    const auto ch = sip_server_.device_manager().ResolveChannel(channel_id);
    if (!ch.has_value()) {
        sink->OnStreamError(404, "Channel Not Found");
        return false;
    }
    if (!ch->online) {
        sink->OnStreamError(404, "Channel Offline");
        return false;
    }
    const RtpTransportMode transport_mode = transport_override.value_or(config_.default_transport);

    const size_t free_ports = port_pool_.FreeCount();
    if (free_ports == 0) {
        sink->OnStreamError(503, "No Available RTP Port");
        return false;
    }

    // Retry up to 8 distinct ports if an external process occupies a port in the configured range.
    // PortPool's round-robin cursor advances past each acquired port so failed ports are skipped.
    const size_t max_attempts = std::min<size_t>(8, free_ports);
    std::unique_ptr<StreamSession> session;
    std::string call_id;

    for (size_t attempt = 0; attempt < max_attempts; ++attempt) {
        const auto port_opt = port_pool_.AcquireEvenPort();
        if (!port_opt.has_value()) {
            break;
        }
        const uint16_t rtp_port = *port_opt;
        call_id = "gw-call-" + std::to_string(next_call_seq_++);
        const uint32_t ssrc = next_ssrc_++;
        if (next_ssrc_ > 999999999u) {
            next_ssrc_ = 100000001u;
        }

        auto candidate = std::make_unique<StreamSession>(
            loop_,
            sip_server_,
            port_pool_,
            channel_id,
            call_id,
            rtp_port,
            ssrc,
            config_,
            [this](const std::string& ch_id, int status, const char* reason, bool send_bye) {
                DestroySession(ch_id, status, reason, send_bye);
            },
            transport_mode,
            ch->peer_ip,
            ch->parent_device_id);

        if (candidate->Start()) {
            session = std::move(candidate);
            break;
        }
        candidate->Close(0, "Start Failed", false);
    }

    if (!session) {
        sink->OnStreamError(500, "Stream Start Failed");
        return false;
    }

    StreamSession* raw = session.get();
    sessions_.emplace(channel_id, std::move(session));
    call_id_to_channel_.emplace(call_id, channel_id);
    raw->AddSink(sink);
    return true;
}

void StreamManager::Unsubscribe(const std::string& channel_id, MediaSink* sink) {
    if (sink == nullptr) {
        return;
    }
    auto it = sessions_.find(channel_id);
    if (it != sessions_.end()) {
        it->second->RemoveSink(sink);
    }
}

size_t StreamManager::ActiveStreamCount() const {
    return sessions_.size();
}

std::optional<StreamStatsSnapshot> StreamManager::FindStreamStats(const std::string& channel_id) const {
    auto it = sessions_.find(channel_id);
    if (it == sessions_.end()) {
        return std::nullopt;
    }
    return it->second->Stats();
}

std::vector<StreamStatsSnapshot> StreamManager::ListStreams() const {
    std::vector<StreamStatsSnapshot> out;
    out.reserve(sessions_.size());
    for (const auto& kv : sessions_) {
        out.push_back(kv.second->Stats());
    }
    return out;
}

void StreamManager::DestroySession(const std::string& channel_id,
                                   int error_status,
                                   const char* reason,
                                   bool send_bye) {
    auto it = sessions_.find(channel_id);
    if (it == sessions_.end()) {
        return;
    }

    // Extract before Close() so re-entrant callbacks cannot double-reclaim or UAF.
    std::unique_ptr<StreamSession> session = std::move(it->second);
    const std::string call_id = session->call_id();
    sessions_.erase(it);
    call_id_to_channel_.erase(call_id);

    session->Close(error_status, reason, send_bye);
}

void StreamManager::OnInviteOk(const std::string& call_id, const SipDialog& dialog) {
    auto cid_it = call_id_to_channel_.find(call_id);
    if (cid_it == call_id_to_channel_.end()) {
        return;
    }
    auto sess_it = sessions_.find(cid_it->second);
    if (sess_it != sessions_.end()) {
        sess_it->second->OnInviteOk(dialog);
    }
}

void StreamManager::OnInviteFailed(const std::string& call_id, int status_code) {
    auto cid_it = call_id_to_channel_.find(call_id);
    if (cid_it == call_id_to_channel_.end()) {
        return;
    }
    const std::string ch_id = cid_it->second;
    const int http_status = (status_code == 404) ? 404 : 502;
    DestroySession(ch_id, http_status, "Device Rejected Invite", false);
}

void StreamManager::OnDialogBye(const std::string& call_id) {
    auto cid_it = call_id_to_channel_.find(call_id);
    if (cid_it == call_id_to_channel_.end()) {
        return;
    }
    const std::string ch_id = cid_it->second;
    DestroySession(ch_id, 502, "Device Closed Stream", false);
}

void StreamManager::OnDeviceInvalidated(const std::string& parent_device_id, const char* reason) {
    // ADR-0006: tear down EVERY active child channel stream owned by this parent device atomically.
    std::vector<std::string> targets;
    for (const auto& kv : sessions_) {
        if (kv.second && kv.second->device_id() == parent_device_id) {
            targets.push_back(kv.first);
        }
    }
    for (const auto& ch_id : targets) {
        DestroySession(ch_id, 503, reason, true);
    }
}

void StreamManager::OnChannelsInvalidated(const std::vector<std::string>& channel_ids) {
    for (const auto& ch_id : channel_ids) {
        DestroySession(ch_id, 503, "Channel Offline", true);
    }
}

} // namespace gb28181
