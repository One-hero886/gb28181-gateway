#include "sip/sip_server.h"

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
      device_manager_(MakeDeviceManagerConfig(config_), std::move(on_device_offline)),
      recv_buf_(kMaxSipMessageBytes + 1) {}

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

    const int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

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
    const std::string resp = BuildSipResponse(req, status_code, reason, extra_headers, "", NextToTag());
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
        return;
    }

    if (msg.method == "REGISTER") {
        HandleRegister(msg, peer, peer_ip, peer_port);
    } else if (msg.method == "MESSAGE") {
        HandleMessage(msg, peer, peer_ip, peer_port);
    } else {
        SendResponse(peer, msg, 405, "Method Not Allowed", {{"Allow", "REGISTER, MESSAGE"}});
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

std::string SipServer::NextToTag() {
    return "gw" + std::to_string(to_tag_seq_++);
}

} // namespace gb28181
