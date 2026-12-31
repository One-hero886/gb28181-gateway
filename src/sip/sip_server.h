#pragma once

#include "reactor/event_loop.h"
#include "rtp/rtp_transport.h"
#include "sip/device_manager.h"
#include "sip/sip_message.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gb28181 {

struct SipServerConfig {
    std::string bind_ip{"0.0.0.0"};
    uint16_t bind_port{5060}; // 0 binds an ephemeral port
    std::string realm{"3402000000"};
    std::string server_id{"34020000002000000001"};
    std::string public_ip{"127.0.0.1"};
    std::string password; // Empty skips Digest auth
    uint64_t keepalive_timeout_ms{90000};
    uint64_t nonce_ttl_ms{30000};
    uint64_t timeout_check_interval_ms{1000};
    uint32_t max_register_expires_sec{kMaxRegisterExpiresSec};
    size_t max_packets_per_tick{256};
    uint64_t invite_t1_ms{500};      // RFC 3261 Timer A initial retransmit interval
    uint64_t invite_max_t1_ms{4000}; // Cap for Timer A exponential backoff
    uint64_t catalog_refresh_ms{0};    // 0 disables periodic Catalog refresh
    uint64_t catalog_query_retry_ms{2000}; // CONTEXT.md §4: retry 2 times at 2s intervals
    uint32_t catalog_query_max_retries{2};
    uint64_t catalog_assembly_timeout_ms{10000};
};

struct SipDialog {
    std::string call_id;
    std::string device_id;  // Parent Device ID
    std::string channel_id; // Playable 20-digit Channel ID (equals device_id on v1 fallback)
    std::string from_tag;
    std::string to_tag;
    std::string remote_uri;
    std::string peer_ip;
    uint16_t peer_port{0};
    uint32_t invite_cseq{1};
    uint32_t next_cseq{2};
    uint32_t ssrc{0};
    uint16_t rtp_port{0};
    bool has_answer_sdp{false};
    RtpTransportMode answer_transport{RtpTransportMode::Udp};
    std::string answer_setup;
    bool confirmed{false};
};

class SipServer {
public:
    using InviteOkCallback = std::function<void(const std::string& call_id, const SipDialog& dialog)>;
    using InviteFailedCallback = std::function<void(const std::string& call_id, int status_code)>;
    using DialogByeCallback = std::function<void(const std::string& call_id)>;
    using DeviceSupersededCallback = std::function<void(const std::string& device_id)>;
    using ChannelsInvalidatedCallback = std::function<void(const std::vector<std::string>& channel_ids)>;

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

    void SetOnInviteOk(InviteOkCallback cb);
    void SetOnInviteFailed(InviteFailedCallback cb);
    void SetOnDialogBye(DialogByeCallback cb);
    void SetOnDeviceOffline(DeviceManager::OfflineCallback cb);
    void SetOnDeviceSuperseded(DeviceSupersededCallback cb);
    void SetOnChannelsInvalidated(ChannelsInvalidatedCallback cb);

    // Sends GB/T 28181 MESSAGE (Query Catalog) to an online device with bounded UDP retries.
    bool SendCatalogQuery(const std::string& device_id);

    // Idempotent for an already-active (call_id, cseq). Sends INVITE with GB28181 headers/SDP and Timer A.
    // Resolves channel_id via DeviceManager (with v1 single-channel fallback) and routes to parent device peer_ip:port.
    bool SendInvite(const std::string& channel_id,
                    uint16_t rtp_port,
                    uint32_t ssrc,
                    const std::string& call_id,
                    uint32_t cseq = 1,
                    RtpTransportMode transport = RtpTransportMode::Udp);

    // Idempotent teardown: sends BYE if confirmed, or CANCEL if still pending, to registered peer_ip:port.
    bool SendBye(const std::string& call_id);

    int fd() const { return fd_; }
    uint16_t local_port() const { return local_port_; }
    uint64_t bad_packets() const { return bad_packets_; }
    const SipServerConfig& config() const { return config_; }
    const DeviceManager& device_manager() const { return device_manager_; }

private:
    struct ActiveDialog {
        SipDialog dialog;
        std::string invite_branch;
        std::string raw_invite;
        TimerId retransmit_timer_id{0};
        uint64_t next_retransmit_ms{500};
        uint64_t elapsed_retransmit_ms{0};
        bool received_provisional{false};
    };

    struct PendingCatalogQuery {
        std::string peer_ip;
        uint16_t peer_port{0};
        std::string call_id;
        std::string branch;
        std::string from_tag;
        std::string raw_message;
        uint32_t sn{0};
        uint32_t retries_sent{0};
        uint64_t retry_interval_ms{2000};
        TimerId retry_timer_id{0};
    };

    void OnMaintenanceTick();
    void ScheduleCatalogQueryRetry(const std::string& device_id);
    void OnCatalogQueryRetry(const std::string& device_id);
    void CancelCatalogQuery(const std::string& device_id);
    void ClearDeviceCatalogState(const std::string& device_id);

    void OnReadable();
    bool SendRaw(const std::string& peer_ip, uint16_t peer_port, std::string_view data);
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
    void HandleBye(const SipMessage& msg,
                   const sockaddr_in& peer,
                   const std::string& peer_ip,
                   uint16_t peer_port);
    void HandleResponse(const SipMessage& msg,
                        const std::string& peer_ip,
                        uint16_t peer_port);
    void ScheduleInviteRetransmit(const std::string& call_id);
    void OnInviteRetransmit(const std::string& call_id);
    void CancelDialogTimer(ActiveDialog& active);
    void SendAck(const SipDialog& dialog, std::string_view via_branch, std::string_view to_header_override = "");
    std::vector<std::pair<std::string, std::string>> BuildDialogHeaders(
        const SipDialog& dialog,
        std::string_view via_branch,
        uint32_t cseq,
        std::string_view method,
        std::string_view to_header_override = "") const;
    std::string NextTag();
    std::string NextBranch();

    EventLoop& loop_;
    SipServerConfig config_;
    DeviceManager device_manager_;
    std::vector<char> recv_buf_;
    int fd_{-1};
    uint16_t local_port_{0};
    TimerId timeout_timer_id_{0};
    uint64_t bad_packets_{0};
    uint64_t to_tag_seq_{1};
    uint64_t branch_seq_{1};
    InviteOkCallback on_invite_ok_;
    InviteFailedCallback on_invite_failed_;
    DialogByeCallback on_dialog_bye_;
    DeviceManager::OfflineCallback on_device_offline_;
    DeviceSupersededCallback on_device_superseded_;
    ChannelsInvalidatedCallback on_channels_invalidated_;
    std::unordered_map<std::string, ActiveDialog> dialogs_;
    CatalogAssembler catalog_assembler_;
    std::unordered_map<std::string, PendingCatalogQuery> pending_catalog_queries_;
    std::unordered_map<std::string, uint64_t> last_catalog_query_ms_;
    uint32_t next_catalog_sn_{1};
    uint64_t next_catalog_call_seq_{1};
    bool* destroyed_flag_{nullptr};
};

} // namespace gb28181
