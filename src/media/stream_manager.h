#pragma once

#include "media/stream_session.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace gb28181 {

using StreamManagerConfig = StreamSessionConfig;

class StreamManager {
public:
    StreamManager(EventLoop& loop,
                  SipServer& sip_server,
                  PortPool& port_pool,
                  StreamManagerConfig config = StreamManagerConfig{});
    ~StreamManager();

    StreamManager(const StreamManager&) = delete;
    StreamManager& operator=(const StreamManager&) = delete;
    StreamManager(StreamManager&&) = delete;
    StreamManager& operator=(StreamManager&&) = delete;

    // Subscribes sink to channel_id (supports Catalog channels and v1 single-channel device fallback):
    // - unknown or Status=OFF channel -> immediately calls sink->OnStreamError(404, ...) and returns false
    // - existing Inviting/Streaming/IdleWait session -> coalesces/reuses without new port/INVITE
    // - cold start -> acquires even port, opens UDP or TCP Passive receiver, sends INVITE to parent device
    bool Subscribe(const std::string& channel_id,
                   MediaSink* sink,
                   std::optional<RtpTransportMode> transport_override = std::nullopt);
    void Unsubscribe(const std::string& channel_id, MediaSink* sink);

    size_t ActiveStreamCount() const;
    std::optional<StreamStatsSnapshot> FindStreamStats(const std::string& channel_id) const;
    std::vector<StreamStatsSnapshot> ListStreams() const;

private:
    void DestroySession(const std::string& channel_id,
                        int error_status,
                        const char* reason,
                        bool send_bye);
    void OnInviteOk(const std::string& call_id, const SipDialog& dialog);
    void OnInviteFailed(const std::string& call_id, int status_code);
    void OnDialogBye(const std::string& call_id);
    void OnDeviceInvalidated(const std::string& parent_device_id, const char* reason);
    void OnChannelsInvalidated(const std::vector<std::string>& channel_ids);

    EventLoop& loop_;
    SipServer& sip_server_;
    PortPool& port_pool_;
    StreamManagerConfig config_;

    std::unordered_map<std::string, std::unique_ptr<StreamSession>> sessions_; // keyed by channel_id
    std::unordered_map<std::string, std::string> call_id_to_channel_;
    uint64_t next_call_seq_{1};
    uint32_t next_ssrc_{100000001u};
    bool stopping_{false};
};

} // namespace gb28181
