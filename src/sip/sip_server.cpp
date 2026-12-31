#include "sip/sip_server.h"

#include "sip/sdp.h"
#include "sip/sip_auth.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace gb28181 {
namespace {

DeviceManagerConfig MakeDeviceManagerConfig(const SipServerConfig& cfg) {
    DeviceManagerConfig dm;
    dm.realm = cfg.realm;
    dm.password = cfg.password;
    dm.keepalive_timeout_ms = cfg.keepalive_timeout_ms;
    dm.nonce_ttl_ms = cfg.nonce_ttl_ms;
    dm.max_register_expires_sec = cfg.max_register_expires_sec;
    return dm;
}

bool AsciiIEqual(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// Strips any ;expires=... header parameter from Contact so echoed Contact never contradicts Expires:.
std::string StripContactExpiresParam(std::string_view contact) {
    size_t search_from = 0;
    bool in_quote = false;
    size_t lt = std::string_view::npos;
    for (size_t i = 0; i < contact.size(); ++i) {
        if (in_quote) {
            if (contact[i] == '\\' && i + 1 < contact.size()) {
                ++i;
            } else if (contact[i] == '"') {
                in_quote = false;
            }
        } else if (contact[i] == '"') {
            in_quote = true;
        } else if (contact[i] == '<') {
            lt = i;
            break;
        }
    }
    if (lt != std::string_view::npos) {
        const size_t gt = contact.find('>', lt + 1);
        if (gt != std::string_view::npos) {
            search_from = gt + 1;
        }
    }

    std::string out(contact.substr(0, search_from));
    std::string_view rest = contact.substr(search_from);
    size_t pos = 0;
    while (pos < rest.size()) {
        // Find next unquoted ';'
        size_t semi = std::string_view::npos;
        bool q = false;
        for (size_t i = pos; i < rest.size(); ++i) {
            if (q) {
                if (rest[i] == '\\' && i + 1 < rest.size()) {
                    ++i;
                } else if (rest[i] == '"') {
                    q = false;
                }
            } else if (rest[i] == '"') {
                q = true;
            } else if (rest[i] == ';') {
                semi = i;
                break;
            }
        }
        if (semi == std::string_view::npos) {
            out.append(rest.substr(pos));
            break;
        }
        out.append(rest.substr(pos, semi - pos));
        // Find end of this parameter (next unquoted ';')
        size_t next_semi = rest.size();
        q = false;
        for (size_t i = semi + 1; i < rest.size(); ++i) {
            if (q) {
                if (rest[i] == '\\' && i + 1 < rest.size()) {
                    ++i;
                } else if (rest[i] == '"') {
                    q = false;
                }
            } else if (rest[i] == '"') {
                q = true;
            } else if (rest[i] == ';') {
                next_semi = i;
                break;
            }
        }
        const std::string_view param = rest.substr(semi + 1, next_semi - semi - 1);
        const size_t eq = param.find('=');
        std::string_view key = (eq == std::string_view::npos) ? param : param.substr(0, eq);
        while (!key.empty() && (key.front() == ' ' || key.front() == '\t')) key.remove_prefix(1);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.remove_suffix(1);
        if (!AsciiIEqual(key, "expires")) {
            out.append(rest.substr(semi, next_semi - semi));
        }
        pos = next_semi;
    }
    return out;
}

} // namespace

SipServer::SipServer(EventLoop& loop,
                     SipServerConfig config,
                     DeviceManager::OfflineCallback on_device_offline)
    : loop_(loop),
      config_(std::move(config)),
      device_manager_(MakeDeviceManagerConfig(config_),
                      [this](const std::string& device_id) {
                          if (on_device_offline_) {
                              DeviceManager::OfflineCallback cb = on_device_offline_;
                              cb(device_id);
                          }
                      }),
      recv_buf_(kMaxSipMessageBytes + 1),
      on_device_offline_(std::move(on_device_offline)) {}

SipServer::~SipServer() {
    if (destroyed_flag_ != nullptr) {
        *destroyed_flag_ = true;
    }
    Stop();
}

bool SipServer::Start() {
    if (fd_ >= 0) {
        return true;
    }

    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }

    // Do not set SO_REUSEADDR on unicast UDP: UDP has no TIME_WAIT, and SO_REUSEADDR
    // lets duplicate instances bind the same SIP port silently instead of failing fast.
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(config_.bind_port);
    if (::inet_pton(AF_INET, config_.bind_ip.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        return false;
    }

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }

    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return false;
    }

    fd_ = fd;
    local_port_ = ::ntohs(addr.sin_port);

    if (!loop_.AddFd(fd_, EPOLLIN, [this](uint32_t events) {
            if ((events & EPOLLERR) != 0 && fd_ >= 0) {
                int err = 0;
                socklen_t err_len = sizeof(err);
                ::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &err_len);
            }
            if ((events & (EPOLLIN | EPOLLERR)) != 0) {
                OnReadable();
            }
        })) {
        ::close(fd_);
        fd_ = -1;
        local_port_ = 0;
        return false;
    }

    const uint64_t check_interval = std::max<uint64_t>(config_.timeout_check_interval_ms, 10);
    timeout_timer_id_ = loop_.RunEvery(check_interval, [this]() {
        device_manager_.CheckTimeouts(EventLoop::NowMs());
    });
    return true;
}

void SipServer::Stop() {
    for (auto& kv : dialogs_) {
        CancelDialogTimer(kv.second);
    }
    dialogs_.clear();
    if (timeout_timer_id_ != 0) {
        loop_.CancelTimer(timeout_timer_id_);
        timeout_timer_id_ = 0;
    }
    if (fd_ >= 0) {
        loop_.DelFd(fd_);
        ::close(fd_);
        fd_ = -1;
    }
    local_port_ = 0;
}

void SipServer::SetOnInviteOk(InviteOkCallback cb) {
    on_invite_ok_ = std::move(cb);
}

void SipServer::SetOnInviteFailed(InviteFailedCallback cb) {
    on_invite_failed_ = std::move(cb);
}

void SipServer::SetOnDialogBye(DialogByeCallback cb) {
    on_dialog_bye_ = std::move(cb);
}

void SipServer::SetOnDeviceOffline(DeviceManager::OfflineCallback cb) {
    on_device_offline_ = std::move(cb);
}

void SipServer::SetOnDeviceSuperseded(DeviceSupersededCallback cb) {
    on_device_superseded_ = std::move(cb);
}

bool SipServer::SendInvite(const std::string& device_id,
                           uint16_t rtp_port,
                           uint32_t ssrc,
                           const std::string& call_id,
                           uint32_t cseq,
                           RtpTransportMode transport) {
    if (fd_ < 0 || rtp_port == 0 || call_id.empty() || cseq == 0) {
        return false;
    }

    auto existing = dialogs_.find(call_id);
    if (existing != dialogs_.end()) {
        // Idempotent for duplicate (call_id, cseq); reject conflicting cseq on same call_id.
        return existing->second.dialog.invite_cseq == cseq;
    }

    const auto dev = device_manager_.FindDevice(device_id);
    if (!dev) {
        return false;
    }

    const std::string branch = NextBranch();
    const std::string from_tag = NextTag();
    const std::string remote_uri = "sip:" + device_id + "@" + dev->peer_ip + ":" + std::to_string(dev->peer_port);
    const std::string sdp = BuildGbInviteSdp(config_.server_id, device_id, config_.public_ip, rtp_port, ssrc, transport);
    const std::string subject = device_id + ":" + FormatGbSsrc(ssrc) + "," + config_.server_id + ":0";

    SipDialog dialog;
    dialog.call_id = call_id;
    dialog.device_id = device_id;
    dialog.from_tag = from_tag;
    dialog.remote_uri = remote_uri;
    dialog.peer_ip = dev->peer_ip;
    dialog.peer_port = dev->peer_port;
    dialog.invite_cseq = cseq;
    dialog.next_cseq = cseq + 1;
    dialog.ssrc = ssrc;
    dialog.rtp_port = rtp_port;
    dialog.confirmed = false;

    auto headers = BuildDialogHeaders(dialog, branch, cseq, "INVITE");
    headers.emplace_back("Contact", "<sip:" + config_.server_id + "@" + config_.public_ip + ":" +
                                        std::to_string(local_port_) + ">");
    headers.emplace_back("Subject", subject);
    headers.emplace_back("Content-Type", "APPLICATION/SDP");
    const std::string raw_invite = BuildSipRequest("INVITE", remote_uri, headers, sdp);

    if (!SendRaw(dev->peer_ip, dev->peer_port, raw_invite)) {
        return false;
    }

    ActiveDialog active;
    active.dialog = std::move(dialog);
    active.invite_branch = branch;
    active.raw_invite = raw_invite;
    active.next_retransmit_ms = (config_.invite_t1_ms > 0) ? config_.invite_t1_ms : 500;

    dialogs_.emplace(call_id, std::move(active));
    ScheduleInviteRetransmit(call_id);
    return true;
}

bool SipServer::SendBye(const std::string& call_id) {
    auto it = dialogs_.find(call_id);
    if (it == dialogs_.end()) {
        return false;
    }

    CancelDialogTimer(it->second);
    const std::string invite_branch = std::move(it->second.invite_branch);
    SipDialog d = std::move(it->second.dialog);
    dialogs_.erase(it);

    // Send BYE/CANCEL to registered peer source address (never private Contact IP).
    // shortcut: v1 best-effort single-shot BYE/CANCEL without Timer E/F retry table (SPEC-v1 §4); upgrade if lossy WAN leaks occur.
    if (d.confirmed || !d.to_tag.empty()) {
        const auto headers = BuildDialogHeaders(d, NextBranch(), d.next_cseq, "BYE");
        const std::string raw_bye = BuildSipRequest("BYE", d.remote_uri, headers);
        SendRaw(d.peer_ip, d.peer_port, raw_bye);
    } else {
        // RFC 3261 §9.1: cancel unconfirmed INVITE using original Via branch and INVITE CSeq.
        const auto headers = BuildDialogHeaders(d, invite_branch, d.invite_cseq, "CANCEL");
        const std::string raw_cancel = BuildSipRequest("CANCEL", d.remote_uri, headers);
        SendRaw(d.peer_ip, d.peer_port, raw_cancel);
    }
    return true;
}

bool SipServer::SendRaw(const std::string& peer_ip, uint16_t peer_port, std::string_view data) {
    if (fd_ < 0 || data.empty()) {
        return false;
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = ::htons(peer_port);
    if (::inet_pton(AF_INET, peer_ip.c_str(), &dst.sin_addr) != 1) {
        return false;
    }
    return SendRaw(dst, data);
}

bool SipServer::SendRaw(const sockaddr_in& peer, std::string_view data) {
    if (fd_ < 0 || data.empty()) {
        return false;
    }
    const ssize_t n = ::sendto(fd_, data.data(), data.size(), 0,
                               reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
    return n == static_cast<ssize_t>(data.size());
}

void SipServer::SendResponse(const sockaddr_in& peer,
                             const SipMessage& req,
                             int status_code,
                             std::string_view reason,
                             const std::vector<std::pair<std::string, std::string>>& extra_headers) {
    const std::string resp = BuildSipResponse(req, status_code, reason, extra_headers, "", NextTag());
    SendRaw(peer, resp);
}

void SipServer::OnReadable() {
    bool destroyed = false;
    bool* prev_flag = destroyed_flag_;
    destroyed_flag_ = &destroyed;

    const size_t budget = (config_.max_packets_per_tick > 0) ? config_.max_packets_per_tick : 1;
    for (size_t i = 0; i < budget; ++i) {
        if (fd_ < 0) {
            break;
        }
        sockaddr_in src{};
        socklen_t src_len = sizeof(src);
        const ssize_t n = ::recvfrom(fd_,
                                     recv_buf_.data(),
                                     recv_buf_.size(),
                                     MSG_TRUNC,
                                     reinterpret_cast<sockaddr*>(&src),
                                     &src_len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0 || static_cast<size_t>(n) > kMaxSipMessageBytes) {
            ++bad_packets_;
            continue;
        }

        char ip_str[INET_ADDRSTRLEN] = {};
        if (::inet_ntop(AF_INET, &src.sin_addr, ip_str, sizeof(ip_str)) == nullptr) {
            ++bad_packets_;
            continue;
        }
        const uint16_t peer_port = ::ntohs(src.sin_port);

        HandleDatagram(recv_buf_.data(), static_cast<size_t>(n), src, ip_str, peer_port);
        if (destroyed) {
            if (prev_flag != nullptr) {
                *prev_flag = true;
            }
            return;
        }
    }

    destroyed_flag_ = prev_flag;
}

void SipServer::HandleDatagram(const char* data,
                               size_t len,
                               const sockaddr_in& peer,
                               const std::string& peer_ip,
                               uint16_t peer_port) {
    SipMessage msg;
    if (!ParseSipMessage(std::string_view(data, len), msg)) {
        ++bad_packets_;
        return;
    }
    if (!msg.is_request) {
        HandleResponse(msg, peer_ip, peer_port);
        return;
    }

    if (msg.method == "REGISTER") {
        HandleRegister(msg, peer, peer_ip, peer_port);
    } else if (msg.method == "MESSAGE") {
        HandleMessage(msg, peer, peer_ip, peer_port);
    } else if (msg.method == "BYE") {
        HandleBye(msg, peer, peer_ip, peer_port);
    } else {
        SendResponse(peer, msg, 405, "Method Not Allowed", {{"Allow", "REGISTER, MESSAGE, BYE"}});
    }
}

void SipServer::HandleRegister(const SipMessage& msg,
                               const sockaddr_in& peer,
                               const std::string& peer_ip,
                               uint16_t peer_port) {
    const auto from = msg.GetHeader("from");
    const auto device_id = from ? ExtractUriUser(*from) : std::nullopt;
    if (!device_id || !IsValidDeviceId(*device_id)) {
        SendResponse(peer, msg, 400, "Bad Request");
        return;
    }

    uint32_t requested_expires = config_.max_register_expires_sec;
    if (!ParseExpires(msg, config_.max_register_expires_sec, requested_expires)) {
        SendResponse(peer, msg, 400, "Bad Request");
        return;
    }

    const auto auth_opt = msg.GetHeader("authorization");

    // Save stack pointer before callback-capable call in case Expires=0 offline callback destroys SipServer.
    bool* flag = destroyed_flag_;
    const RegisterResult res = device_manager_.HandleRegister(
        *device_id, peer_ip, peer_port, auth_opt, requested_expires, EventLoop::NowMs(), msg.request_uri);
    if (flag != nullptr && *flag) {
        return;
    }

    if (res.status_code == 400) {
        SendResponse(peer, msg, 400, "Bad Request");
    } else if (res.status_code == 401) {
        SendResponse(peer, msg, 401, "Unauthorized",
                     {{"WWW-Authenticate", BuildWwwAuthenticateHeader(config_.realm, res.challenge_nonce)}});
    } else if (res.status_code == 500) {
        SendResponse(peer, msg, 500, "Internal Server Error");
    } else {
        std::vector<std::pair<std::string, std::string>> extra;
        // RFC 3261 §10.3: omit Contact on Expires=0 deregister; strip client ;expires= so clamped Expires governs.
        if (res.granted_expires > 0) {
            if (auto contact = msg.GetHeader("contact")) {
                extra.emplace_back("Contact", StripContactExpiresParam(*contact));
            }
        }
        extra.emplace_back("Expires", std::to_string(res.granted_expires));
        SendResponse(peer, msg, 200, "OK", extra);

        if (res.superseded && on_device_superseded_) {
            DeviceSupersededCallback cb = on_device_superseded_;
            cb(*device_id);
        }
    }
}

void SipServer::HandleMessage(const SipMessage& msg,
                              const sockaddr_in& peer,
                              const std::string& peer_ip,
                              uint16_t peer_port) {
    const auto cmd_type = ExtractXmlTag(msg.body, "CmdType");
    if (cmd_type && *cmd_type == "Keepalive") {
        const auto device_id = ExtractXmlTag(msg.body, "DeviceID");
        if (!device_id || !IsValidDeviceId(*device_id)) {
            SendResponse(peer, msg, 400, "Bad Request");
            return;
        }
        if (device_manager_.HandleKeepalive(*device_id, peer_ip, peer_port, EventLoop::NowMs())) {
            SendResponse(peer, msg, 200, "OK");
        } else {
            SendResponse(peer, msg, 403, "Forbidden");
        }
        return;
    }

    // Non-Keepalive MESSAGE (e.g., Catalog, Alarm) replies 200 OK without altering online state.
    SendResponse(peer, msg, 200, "OK");
}

void SipServer::HandleBye(const SipMessage& msg,
                          const sockaddr_in& peer,
                          const std::string& peer_ip,
                          uint16_t peer_port) {
    const auto call_id_opt = msg.GetHeader("call-id");
    if (!call_id_opt) {
        SendResponse(peer, msg, 400, "Bad Request");
        return;
    }
    const std::string call_id(*call_id_opt);
    auto it = dialogs_.find(call_id);
    if (it == dialogs_.end() ||
        !it->second.dialog.confirmed ||
        it->second.dialog.peer_ip != peer_ip ||
        it->second.dialog.peer_port != peer_port) {
        SendResponse(peer, msg, 481, "Call/Transaction Does Not Exist");
        return;
    }

    // RFC 3261 §12.2.2: verify dialog tags (peer's To tag == our from_tag, peer's From tag == peer's to_tag).
    const auto req_to_tag = ExtractHeaderParam(msg.GetHeader("to").value_or(""), "tag");
    const auto req_from_tag = ExtractHeaderParam(msg.GetHeader("from").value_or(""), "tag");
    const SipDialog& d = it->second.dialog;
    if (!req_to_tag || *req_to_tag != d.from_tag ||
        (!d.to_tag.empty() && (!req_from_tag || *req_from_tag != d.to_tag))) {
        SendResponse(peer, msg, 481, "Call/Transaction Does Not Exist");
        return;
    }

    CancelDialogTimer(it->second);
    dialogs_.erase(it);
    SendResponse(peer, msg, 200, "OK");

    if (on_dialog_bye_) {
        DialogByeCallback cb = on_dialog_bye_;
        cb(call_id);
    }
}

void SipServer::HandleResponse(const SipMessage& msg,
                               const std::string& peer_ip,
                               uint16_t peer_port) {
    const auto call_id_opt = msg.GetHeader("call-id");
    const auto cseq_opt = msg.GetHeader("cseq");
    if (!call_id_opt || !cseq_opt) {
        return;
    }

    uint32_t cseq_num = 0;
    std::string cseq_method;
    if (!ParseCSeq(*cseq_opt, cseq_num, cseq_method) || cseq_method != "INVITE") {
        return;
    }

    const std::string call_id(*call_id_opt);
    auto it = dialogs_.find(call_id);
    if (it == dialogs_.end()) {
        return;
    }

    ActiveDialog& active = it->second;
    if (active.dialog.invite_cseq != cseq_num ||
        active.dialog.peer_ip != peer_ip ||
        active.dialog.peer_port != peer_port) {
        return;
    }

    // RFC 3261 §17.1.3: match top Via branch and From tag against our INVITE transaction.
    const auto via_branch = ExtractHeaderParam(msg.GetHeader("via").value_or(""), "branch");
    const auto from_tag = ExtractHeaderParam(msg.GetHeader("from").value_or(""), "tag");
    if (!via_branch || *via_branch != active.invite_branch ||
        !from_tag || *from_tag != active.dialog.from_tag) {
        return;
    }

    // Any matched 1xx-6xx response terminates RFC 3261 Timer A INVITE retransmissions.
    CancelDialogTimer(active);

    if (msg.status_code >= 100 && msg.status_code < 200) {
        if (!active.dialog.confirmed) {
            active.received_provisional = true;
        }
        return;
    }

    if (msg.status_code >= 200 && msg.status_code < 300) {
        const auto resp_to_tag = ExtractHeaderParam(msg.GetHeader("to").value_or(""), "tag");
        if (active.dialog.confirmed) {
            // Protect established to_tag against stray/forked 2xx responses.
            if (!active.dialog.to_tag.empty() && (!resp_to_tag || *resp_to_tag != active.dialog.to_tag)) {
                return;
            }
            SendAck(active.dialog, NextBranch());
            return;
        }

        if (resp_to_tag) {
            active.dialog.to_tag = *resp_to_tag;
        }

        // RFC 3261 §17.1.1.3: 2xx ACK uses a new Via branch and is always sent to registered peer_ip:port.
        SendAck(active.dialog, NextBranch());

        if (!msg.body.empty()) {
            GbSdpInfo sdp_info;
            if (ParseGbSdp(msg.body, sdp_info)) {
                active.dialog.has_answer_sdp = true;
                active.dialog.answer_transport = sdp_info.transport;
                active.dialog.answer_setup = sdp_info.setup;
                if (sdp_info.has_ssrc) {
                    active.dialog.ssrc = sdp_info.ssrc;
                }
            }
        }
        active.dialog.confirmed = true;
        if (on_invite_ok_) {
            const SipDialog dialog_copy = active.dialog;
            InviteOkCallback cb = on_invite_ok_;
            cb(call_id, dialog_copy);
        }
        return;
    }

    if (msg.status_code >= 300 && msg.status_code <= 699) {
        if (active.dialog.confirmed) {
            return;
        }
        // RFC 3261 §17.1.1.3: non-2xx ACK reuses original INVITE Via branch and echoes response To header.
        const std::string_view to_override = msg.GetHeader("to").value_or("");
        SendAck(active.dialog, active.invite_branch, to_override);

        dialogs_.erase(it);
        if (on_invite_failed_) {
            InviteFailedCallback cb = on_invite_failed_;
            cb(call_id, msg.status_code);
        }
    }
}

void SipServer::ScheduleInviteRetransmit(const std::string& call_id) {
    auto it = dialogs_.find(call_id);
    if (it == dialogs_.end()) {
        return;
    }
    ActiveDialog& active = it->second;
    CancelDialogTimer(active);
    const uint64_t delay = active.next_retransmit_ms;
    active.retransmit_timer_id = loop_.RunAfter(delay, [this, call_id]() {
        OnInviteRetransmit(call_id);
    });
}

void SipServer::OnInviteRetransmit(const std::string& call_id) {
    auto it = dialogs_.find(call_id);
    if (it == dialogs_.end()) {
        return;
    }
    ActiveDialog& active = it->second;
    active.retransmit_timer_id = 0;
    if (active.received_provisional || active.dialog.confirmed || fd_ < 0) {
        return;
    }

    const uint64_t base_t1 = (config_.invite_t1_ms > 0) ? config_.invite_t1_ms : 500;
    const uint64_t timer_b_ms = base_t1 * 64ULL;
    active.elapsed_retransmit_ms += active.next_retransmit_ms;
    if (active.elapsed_retransmit_ms >= timer_b_ms) {
        dialogs_.erase(it);
        if (on_invite_failed_) {
            InviteFailedCallback cb = on_invite_failed_;
            cb(call_id, 408);
        }
        return;
    }

    SendRaw(active.dialog.peer_ip, active.dialog.peer_port, active.raw_invite);

    const uint64_t cap = std::max<uint64_t>(config_.invite_max_t1_ms, base_t1);
    if (active.next_retransmit_ms < cap) {
        active.next_retransmit_ms = std::min(active.next_retransmit_ms * 2, cap);
    }
    ScheduleInviteRetransmit(call_id);
}

void SipServer::CancelDialogTimer(ActiveDialog& active) {
    if (active.retransmit_timer_id != 0) {
        loop_.CancelTimer(active.retransmit_timer_id);
        active.retransmit_timer_id = 0;
    }
}

std::vector<std::pair<std::string, std::string>> SipServer::BuildDialogHeaders(
    const SipDialog& dialog,
    std::string_view via_branch,
    uint32_t cseq,
    std::string_view method,
    std::string_view to_header_override) const {
    std::string to_hdr;
    if (!to_header_override.empty()) {
        to_hdr.assign(to_header_override);
    } else {
        to_hdr = "<sip:" + dialog.device_id + "@" + config_.realm + ">";
        if (!dialog.to_tag.empty()) {
            to_hdr += ";tag=" + dialog.to_tag;
        }
    }
    return {
        {"Via", "SIP/2.0/UDP " + config_.public_ip + ":" + std::to_string(local_port_) +
                    ";rport;branch=" + std::string(via_branch)},
        {"From", "<sip:" + config_.server_id + "@" + config_.realm + ">;tag=" + dialog.from_tag},
        {"To", std::move(to_hdr)},
        {"Call-ID", dialog.call_id},
        {"CSeq", std::to_string(cseq) + " " + std::string(method)},
        {"Max-Forwards", "70"},
    };
}

void SipServer::SendAck(const SipDialog& dialog,
                        std::string_view via_branch,
                        std::string_view to_header_override) {
    const auto headers = BuildDialogHeaders(dialog, via_branch, dialog.invite_cseq, "ACK", to_header_override);
    const std::string raw_ack = BuildSipRequest("ACK", dialog.remote_uri, headers);
    SendRaw(dialog.peer_ip, dialog.peer_port, raw_ack);
}

std::string SipServer::NextTag() {
    return "gw" + std::to_string(to_tag_seq_++);
}

std::string SipServer::NextBranch() {
    return "z9hG4bK-gw-" + std::to_string(branch_seq_++);
}

} // namespace gb28181
