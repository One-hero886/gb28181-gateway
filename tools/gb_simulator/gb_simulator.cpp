#include "gb_simulator.h"

#include "sip/sdp.h"
#include "sip/sip_auth.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace gb28181 {
namespace {

template <typename T>
bool ParseUintArg(std::string_view raw, T& out) {
    if (raw.empty()) return false;
    uint64_t val = 0;
    const auto res = std::from_chars(raw.data(), raw.data() + raw.size(), val);
    if (res.ec != std::errc{} || res.ptr != raw.data() + raw.size()) return false;
    if (val > static_cast<uint64_t>(std::numeric_limits<T>::max())) return false;
    out = static_cast<T>(val);
    return true;
}

std::string DetectLocalIpForTarget(const std::string& target_ip, uint16_t target_port) {
    if (target_ip == "127.0.0.1") {
        return "127.0.0.1";
    }
    const int probe = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (probe < 0) return "127.0.0.1";
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(target_port);
    std::string out = "127.0.0.1";
    if (::inet_pton(AF_INET, target_ip.c_str(), &dst.sin_addr) == 1 &&
        ::connect(probe, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        char buf[INET_ADDRSTRLEN] = {};
        if (::getsockname(probe, reinterpret_cast<sockaddr*>(&local), &len) == 0 &&
            ::inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf)) != nullptr) {
            out.assign(buf);
        }
    }
    ::close(probe);
    return out;
}

std::string BuildSendonlySdp(std::string_view device_id,
                             std::string_view local_ip,
                             uint16_t local_port,
                             uint32_t ssrc) {
    std::string sdp;
    sdp += "v=0\r\n";
    sdp += "o=";
    sdp += device_id;
    sdp += " 0 0 IN IP4 ";
    sdp += local_ip;
    sdp += "\r\n";
    sdp += "s=Play\r\n";
    sdp += "c=IN IP4 ";
    sdp += local_ip;
    sdp += "\r\n";
    sdp += "t=0 0\r\n";
    sdp += "m=video ";
    sdp += std::to_string(local_port);
    sdp += " RTP/AVP 96\r\n";
    sdp += "a=sendonly\r\n";
    sdp += "a=rtpmap:96 PS/90000\r\n";
    sdp += "y=";
    sdp += FormatGbSsrc(ssrc);
    sdp += "\r\n";
    return sdp;
}

bool PackHasVideoPesPts(const std::vector<uint8_t>& pack) {
    for (size_t i = 0; i + 8 < pack.size(); ++i) {
        if (pack[i] == 0x00 && pack[i + 1] == 0x00 && pack[i + 2] == 0x01 &&
            pack[i + 3] >= 0xE0 && pack[i + 3] <= 0xEF &&
            (pack[i + 6] & 0xC0) == 0x80) {
            const uint8_t pts_dts_flags = (pack[i + 7] >> 6) & 0x03;
            if (pts_dts_flags >= 2) {
                return true;
            }
        }
    }
    return false;
}

// Groups multi-sector MPEG-2 PS packs (e.g. 2KB VOB sectors) belonging to the same video frame
// so --fps paces by actual video frames rather than raw 2KB sectors.
std::vector<std::vector<uint8_t>> GroupPacksByVideoFrame(std::vector<std::vector<uint8_t>> packs) {
    size_t pts_packs = 0;
    for (const auto& p : packs) {
        if (PackHasVideoPesPts(p)) ++pts_packs;
    }
    if (pts_packs < 2 || pts_packs == packs.size()) {
        return packs;
    }

    std::vector<std::vector<uint8_t>> grouped;
    grouped.reserve(pts_packs);
    for (auto& p : packs) {
        if (grouped.empty() || PackHasVideoPesPts(p)) {
            grouped.push_back(std::move(p));
        } else {
            grouped.back().insert(grouped.back().end(), p.begin(), p.end());
        }
    }
    return grouped;
}

} // namespace

bool ParseSimulatorCliArgs(int argc,
                           char** argv,
                           GbSimulatorConfig& config,
                           bool& show_help,
                           std::string& err) {
    show_help = false;
    err.clear();

    auto need_val = [&](int& idx, std::string_view flag, std::string_view& out) -> bool {
        if (idx + 1 >= argc) {
            err = "missing value after " + std::string(flag);
            return false;
        }
        out = argv[++idx];
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        std::string_view val;
        if (arg == "-h" || arg == "--help") {
            show_help = true;
            return true;
        } else if (arg == "--server-ip") {
            if (!need_val(i, arg, val)) return false;
            config.server_ip.assign(val);
        } else if (arg == "--server-port") {
            if (!need_val(i, arg, val) || !ParseUintArg(val, config.server_port) || config.server_port == 0) {
                err = "invalid --server-port";
                return false;
            }
        } else if (arg == "--server-id") {
            if (!need_val(i, arg, val)) return false;
            config.server_id.assign(val);
        } else if (arg == "--realm") {
            if (!need_val(i, arg, val)) return false;
            config.realm.assign(val);
        } else if (arg == "--device-id") {
            if (!need_val(i, arg, val)) return false;
            config.device_id.assign(val);
        } else if (arg == "--password") {
            if (!need_val(i, arg, val)) return false;
            config.password.assign(val);
        } else if (arg == "--ps-file") {
            if (!need_val(i, arg, val)) return false;
            config.ps_file.assign(val);
        } else if (arg == "--fps") {
            if (!need_val(i, arg, val) || !ParseUintArg(val, config.fps) || config.fps == 0 || config.fps > 120) {
                err = "invalid --fps (expected 1..120)";
                return false;
            }
        } else if (arg == "--start-seq") {
            if (!need_val(i, arg, val) || !ParseUintArg(val, config.start_seq)) {
                err = "invalid --start-seq";
                return false;
            }
        } else if (arg == "--reorder") {
            if (!need_val(i, arg, val) || !ParseUintArg(val, config.reorder_pct) || config.reorder_pct > 100) {
                err = "invalid --reorder (expected 0..100)";
                return false;
            }
        } else if (arg == "--loss") {
            if (!need_val(i, arg, val) || !ParseUintArg(val, config.loss_pct) || config.loss_pct > 100) {
                err = "invalid --loss (expected 0..100)";
                return false;
            }
        } else if (arg == "--seed") {
            if (!need_val(i, arg, val) || !ParseUintArg(val, config.seed)) {
                err = "invalid --seed";
                return false;
            }
        } else if (arg == "--keepalive-ms") {
            if (!need_val(i, arg, val) || !ParseUintArg(val, config.keepalive_interval_ms) ||
                config.keepalive_interval_ms == 0) {
                err = "invalid --keepalive-ms";
                return false;
            }
        } else if (arg == "--no-rtp") {
            config.no_rtp = true;
        } else if (arg == "--stop-after-ms") {
            if (!need_val(i, arg, val) || !ParseUintArg(val, config.stop_after_ms)) {
                err = "invalid --stop-after-ms";
                return false;
            }
        } else {
            err = "unknown argument: " + std::string(arg);
            return false;
        }
    }

    if (!IsValidDeviceId(config.device_id)) {
        err = "invalid --device-id (must be 20 digits)";
        return false;
    }
    return true;
}

GbSimulator::GbSimulator(EventLoop& loop, GbSimulatorConfig config)
    : loop_(loop),
      config_(std::move(config)),
      recv_buf_(65536),
      reg_call_id_("sim-reg-" + config_.device_id),
      reg_from_tag_("simtag1") {}

GbSimulator::~GbSimulator() {
    Stop();
}

void GbSimulator::SetPsPacks(std::vector<std::vector<uint8_t>> packs) {
    ps_packs_ = std::move(packs);
    ps_loop_duration_90k_ = ComputePsLoopDuration90k(
        ps_packs_, static_cast<int64_t>(90000u / std::max<uint32_t>(1, config_.fps)));
}

bool GbSimulator::Start(std::string* err) {
    if (fd_ >= 0) return true;

    in_addr parsed_srv{};
    if (::inet_pton(AF_INET, config_.server_ip.c_str(), &parsed_srv) != 1) {
        if (err) *err = "invalid --server-ip (expected IPv4 address): " + config_.server_ip;
        return false;
    }

    if (!config_.no_rtp && ps_packs_.empty()) {
        if (config_.ps_file.empty()) {
            if (err) *err = "missing --ps-file (or pass --no-rtp)";
            return false;
        }
        std::ifstream ifs(config_.ps_file, std::ios::binary);
        if (!ifs.is_open()) {
            if (err) *err = "failed to open ps file: " + config_.ps_file;
            return false;
        }
        std::vector<uint8_t> raw((std::istreambuf_iterator<char>(ifs)),
                                 std::istreambuf_iterator<char>());
        ps_packs_ = GroupPacksByVideoFrame(SplitPsIntoPacks(raw.data(), raw.size()));
        if (ps_packs_.empty()) {
            if (err) *err = "ps file contains no MPEG-PS packs: " + config_.ps_file;
            return false;
        }
        ps_loop_duration_90k_ = ComputePsLoopDuration90k(
            ps_packs_, static_cast<int64_t>(90000u / std::max<uint32_t>(1, config_.fps)));
    }

    fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ < 0) {
        if (err) *err = "failed to create simulator UDP socket";
        return false;
    }

    const std::string bind_ip = (config_.server_ip == "127.0.0.1") ? "127.0.0.1" : "0.0.0.0";
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(0);
    if (::inet_pton(AF_INET, bind_ip.c_str(), &bind_addr.sin_addr) != 1 ||
        ::bind(fd_, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        if (err) *err = "failed to bind simulator UDP socket";
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    socklen_t len = sizeof(bind_addr);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&bind_addr), &len) == 0) {
        local_port_ = ntohs(bind_addr.sin_port);
    }

    // Separate UDP socket for RTP media so 200 OK SDP m=video never shares the SIP control port
    // (matches real GB28181 cameras and keeps Wireshark SIP/RTP dissectors cleanly separated).
    rtp_fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (rtp_fd_ < 0) {
        if (err) *err = "failed to create simulator RTP UDP socket";
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    sockaddr_in rtp_bind{};
    rtp_bind.sin_family = AF_INET;
    rtp_bind.sin_port = htons(0);
    // Always bind RTP sender to INADDR_ANY so local SIP (127.0.0.1) can still push RTP
    // to a cloud server's public_ip advertised in INVITE SDP without EINVAL.
    rtp_bind.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(rtp_fd_, reinterpret_cast<const sockaddr*>(&rtp_bind), sizeof(rtp_bind)) != 0) {
        if (err) *err = "failed to bind simulator RTP UDP socket";
        ::close(rtp_fd_);
        rtp_fd_ = -1;
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    socklen_t rtp_len = sizeof(rtp_bind);
    if (::getsockname(rtp_fd_, reinterpret_cast<sockaddr*>(&rtp_bind), &rtp_len) == 0) {
        rtp_local_port_ = ntohs(rtp_bind.sin_port);
    }

    local_ip_ = DetectLocalIpForTarget(config_.server_ip, config_.server_port);

    if (!loop_.AddFd(fd_, EPOLLIN, [this](uint32_t) { OnReadable(); })) {
        if (err) *err = "failed to register simulator fd on EventLoop";
        ::close(rtp_fd_);
        rtp_fd_ = -1;
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    SendRegister("");
    register_retry_timer_ = loop_.RunEvery(config_.register_retry_ms, [this]() {
        if (!stats_.registered) {
            SendRegister("");
        }
    });

    std::fprintf(stderr,
                 "level=info event=simulator_started device_id=%s local_port=%u server=%s:%u "
                 "ps_packs=%zu start_seq=%u reorder=%u loss=%u seed=%u no_rtp=%d\n",
                 config_.device_id.c_str(),
                 static_cast<unsigned>(local_port_),
                 config_.server_ip.c_str(),
                 static_cast<unsigned>(config_.server_port),
                 ps_packs_.size(),
                 static_cast<unsigned>(config_.start_seq),
                 config_.reorder_pct,
                 config_.loss_pct,
                 config_.seed,
                 config_.no_rtp ? 1 : 0);
    std::fflush(stderr);
    return true;
}

void GbSimulator::Stop() {
    StopRtpPacing();
    if (register_retry_timer_ != 0) {
        loop_.CancelTimer(register_retry_timer_);
        register_retry_timer_ = 0;
    }
    if (keepalive_timer_ != 0) {
        loop_.CancelTimer(keepalive_timer_);
        keepalive_timer_ = 0;
    }
    if (rtp_fd_ >= 0) {
        ::close(rtp_fd_);
        rtp_fd_ = -1;
    }
    if (fd_ >= 0) {
        loop_.DelFd(fd_);
        ::close(fd_);
        fd_ = -1;
        std::fprintf(stderr,
                     "level=info event=simulator_stopped rtp_packets=%llu rtp_bytes=%llu "
                     "invites=%llu acks=%llu byes=%llu cancels=%llu\n",
                     static_cast<unsigned long long>(stats_.rtp_packets_sent),
                     static_cast<unsigned long long>(stats_.rtp_bytes_sent),
                     static_cast<unsigned long long>(stats_.invites_received),
                     static_cast<unsigned long long>(stats_.acks_received),
                     static_cast<unsigned long long>(stats_.byes_received),
                     static_cast<unsigned long long>(stats_.cancels_received));
        std::fflush(stderr);
    }
}

void GbSimulator::OnReadable() {
    for (int i = 0; i < 64; ++i) {
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        const ssize_t n = ::recvfrom(fd_,
                                     recv_buf_.data(),
                                     recv_buf_.size(),
                                     0,
                                     reinterpret_cast<sockaddr*>(&peer),
                                     &peer_len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        SipMessage msg;
        if (!ParseSipMessage(std::string_view(recv_buf_.data(), static_cast<size_t>(n)), msg)) {
            continue;
        }
        HandleMessage(msg, peer);
    }
}

void GbSimulator::HandleMessage(const SipMessage& msg, const sockaddr_in& peer) {
    if (!msg.is_request) {
        HandleResponse(msg);
        return;
    }
    if (msg.method == "INVITE") {
        HandleInvite(msg, peer);
    } else if (msg.method == "ACK") {
        HandleAck(msg);
    } else if (msg.method == "BYE") {
        HandleByeOrCancel(msg, peer, false);
    } else if (msg.method == "CANCEL") {
        HandleByeOrCancel(msg, peer, true);
    }
}

void GbSimulator::HandleResponse(const SipMessage& msg) {
    uint32_t cseq_num = 0;
    std::string cseq_method;
    const auto cseq_hdr = msg.GetHeader("cseq");
    if (!cseq_hdr || !ParseCSeq(*cseq_hdr, cseq_num, cseq_method)) return;

    if (cseq_method == "REGISTER") {
        if (msg.status_code == 401) {
            ++stats_.auth_challenges;
            if (last_register_had_auth_) {
                // Prevent an unbounded REGISTER/401 packet storm when password is wrong;
                // let register_retry_timer_ pace future retries.
                std::fprintf(stderr, "level=error event=register_auth_failed device_id=%s\n",
                             config_.device_id.c_str());
                std::fflush(stderr);
                return;
            }
            const auto www = msg.GetHeader("www-authenticate");
            DigestChallengeParams chal;
            if (!www || !ParseWwwAuthenticateHeader(*www, chal)) return;

            const std::string uri = "sip:" + config_.server_id + "@" + config_.server_ip + ":" +
                                    std::to_string(config_.server_port);
            const bool use_qop_auth = chal.qop.find("auth") != std::string::npos;
            const std::string qop = use_qop_auth ? "auth" : "";
            const std::string nc = use_qop_auth ? "00000001" : "";
            const std::string cnonce = use_qop_auth ? "a1b2c3d4" : "";
            const std::string response = ComputeDigestResponse(
                config_.device_id, chal.realm, config_.password, "REGISTER", uri, chal.nonce,
                qop, nc, cnonce);

            std::string auth = "Digest username=\"" + config_.device_id + "\", realm=\"" +
                               chal.realm + "\", nonce=\"" + chal.nonce + "\", uri=\"" + uri +
                               "\", response=\"" + response + "\", algorithm=MD5";
            if (use_qop_auth) {
                auth += ", qop=auth, nc=" + nc + ", cnonce=\"" + cnonce + "\"";
            }
            SendRegister(auth);
        } else if (msg.status_code == 200) {
            stats_.registered = true;
            ++stats_.registered_count;
            if (register_retry_timer_ != 0) {
                loop_.CancelTimer(register_retry_timer_);
                register_retry_timer_ = 0;
            }
            std::fprintf(stderr, "level=info event=registered device_id=%s\n",
                         config_.device_id.c_str());
            std::fflush(stderr);

            SendKeepalive();
            if (keepalive_timer_ == 0) {
                keepalive_timer_ = loop_.RunEvery(config_.keepalive_interval_ms, [this]() {
                    SendKeepalive();
                });
            }
        }
    } else if (cseq_method == "MESSAGE" && msg.status_code == 200) {
        ++stats_.keepalive_oks;
    }
}

void GbSimulator::HandleInvite(const SipMessage& msg, const sockaddr_in& peer) {
    ++stats_.invites_received;
    const auto call_id = msg.GetHeader("call-id");
    if (!call_id) return;

    // Timer A retransmitted INVITE for the already-active dialog: re-send 200 OK with the
    // same to_tag/ssrc without tearing down active RTP streaming.
    if (media_.active && media_.call_id == *call_id) {
        const std::string resp_sdp = BuildSendonlySdp(config_.device_id, local_ip_, rtp_local_port_, media_.ssrc);
        const std::vector<std::pair<std::string, std::string>> extra = {
            {"Contact", "<sip:" + config_.device_id + "@" + local_ip_ + ":" + std::to_string(local_port_) + ">"},
            {"Content-Type", "application/sdp"},
        };
        const std::string resp = BuildSipResponse(msg, 200, "OK", extra, resp_sdp, media_.to_tag);
        ::sendto(fd_, resp.data(), resp.size(), 0,
                 reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
        return;
    }

    GbSdpInfo sdp;
    if (!ParseGbSdp(msg.body, sdp)) {
        const std::string resp = BuildSipResponse(msg, 400, "Bad SDP");
        ::sendto(fd_, resp.data(), resp.size(), 0,
                 reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
        return;
    }

    StopRtpPacing();
    media_ = MediaSession{};
    media_.active = true;
    media_.call_id.assign(*call_id);
    media_.to_tag = "simto" + std::to_string(to_tag_seq_++);
    media_.dst_ip = sdp.ip;
    media_.dst_port = sdp.port;
    media_.ssrc = sdp.has_ssrc ? sdp.ssrc : 100000001u;
    media_.rtp_seq = config_.start_seq;

    const std::string resp_sdp = BuildSendonlySdp(config_.device_id, local_ip_, rtp_local_port_, media_.ssrc);
    const std::vector<std::pair<std::string, std::string>> extra = {
        {"Contact", "<sip:" + config_.device_id + "@" + local_ip_ + ":" + std::to_string(local_port_) + ">"},
        {"Content-Type", "application/sdp"},
    };
    const std::string resp = BuildSipResponse(msg, 200, "OK", extra, resp_sdp, media_.to_tag);
    ::sendto(fd_, resp.data(), resp.size(), 0,
             reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));

    std::fprintf(stderr, "level=info event=invite_ok call_id=%s dst=%s:%u ssrc=%u\n",
                 media_.call_id.c_str(),
                 media_.dst_ip.c_str(),
                 static_cast<unsigned>(media_.dst_port),
                 media_.ssrc);
    std::fflush(stderr);
}

void GbSimulator::HandleAck(const SipMessage& msg) {
    const auto call_id = msg.GetHeader("call-id");
    if (!call_id || !media_.active || media_.call_id != *call_id) return;

    ++stats_.acks_received;
    std::fprintf(stderr, "level=info event=ack_received call_id=%s no_rtp=%d\n",
                 media_.call_id.c_str(), config_.no_rtp ? 1 : 0);
    std::fflush(stderr);

    if (!config_.no_rtp && !media_.streaming) {
        StartRtpPacing();
    }
}

void GbSimulator::HandleByeOrCancel(const SipMessage& msg, const sockaddr_in& peer, bool is_cancel) {
    const auto call_id = msg.GetHeader("call-id");
    if (is_cancel) {
        ++stats_.cancels_received;
    } else {
        ++stats_.byes_received;
    }

    if (call_id && media_.active && media_.call_id == *call_id) {
        StopRtpPacing();
        media_.active = false;
    }

    const std::string resp = BuildSipResponse(msg, 200, "OK");
    ::sendto(fd_, resp.data(), resp.size(), 0,
             reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));

    std::fprintf(stderr, "level=info event=%s call_id=%s\n",
                 is_cancel ? "cancel_received" : "bye_received",
                 call_id ? std::string(*call_id).c_str() : "");
    std::fflush(stderr);
}

void GbSimulator::SendRegister(const std::string& auth_header) {
    ++reg_cseq_;
    ++stats_.register_sent;
    last_register_had_auth_ = !auth_header.empty();
    const std::string req_uri = "sip:" + config_.server_id + "@" + config_.server_ip + ":" +
                                std::to_string(config_.server_port);
    const std::string aor = "<sip:" + config_.device_id + "@" + config_.realm + ">";

    std::vector<std::pair<std::string, std::string>> headers = {
        {"Via", "SIP/2.0/UDP " + local_ip_ + ":" + std::to_string(local_port_) + ";rport;branch=" + NextBranch()},
        {"From", aor + ";tag=" + reg_from_tag_},
        {"To", aor},
        {"Call-ID", reg_call_id_},
        {"CSeq", std::to_string(reg_cseq_) + " REGISTER"},
        {"Contact", "<sip:" + config_.device_id + "@" + local_ip_ + ":" + std::to_string(local_port_) + ">"},
        {"Max-Forwards", "70"},
        {"Expires", "3600"},
    };
    if (!auth_header.empty()) {
        headers.emplace_back("Authorization", auth_header);
    }

    const std::string req = BuildSipRequest("REGISTER", req_uri, headers);
    SendDatagram(fd_, config_.server_ip, config_.server_port, req.data(), req.size());
}

void GbSimulator::SendKeepalive() {
    ++keepalive_cseq_;
    ++keepalive_sn_;
    ++stats_.keepalives_sent;

    const std::string req_uri = "sip:" + config_.server_id + "@" + config_.server_ip + ":" +
                                std::to_string(config_.server_port);
    const std::string body =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Notify>\r\n"
        "<CmdType>Keepalive</CmdType>\r\n"
        "<SN>" + std::to_string(keepalive_sn_) + "</SN>\r\n"
        "<DeviceID>" + config_.device_id + "</DeviceID>\r\n"
        "<Status>OK</Status>\r\n"
        "</Notify>\r\n";

    const std::vector<std::pair<std::string, std::string>> headers = {
        {"Via", "SIP/2.0/UDP " + local_ip_ + ":" + std::to_string(local_port_) + ";rport;branch=" + NextBranch()},
        {"From", "<sip:" + config_.device_id + "@" + config_.realm + ">;tag=ka" + std::to_string(keepalive_cseq_)},
        {"To", "<sip:" + config_.server_id + "@" + config_.realm + ">"},
        {"Call-ID", "sim-ka-" + config_.device_id + "-" + std::to_string(keepalive_cseq_)},
        {"CSeq", std::to_string(keepalive_cseq_) + " MESSAGE"},
        {"Content-Type", "Application/MANSCDP+xml"},
        {"Max-Forwards", "70"},
    };

    const std::string req = BuildSipRequest("MESSAGE", req_uri, headers, body);
    SendDatagram(fd_, config_.server_ip, config_.server_port, req.data(), req.size());
}

size_t GbSimulator::PacksPerBurst() const {
    if (ps_packs_.empty()) return 0;
    return (ps_packs_[0].size() >= config_.max_payload_bytes * 4)
               ? 1u
               : std::min<size_t>(2, ps_packs_.size());
}

void GbSimulator::StartRtpPacing() {
    if (ps_packs_.empty()) return;
    StopRtpPacing();

    media_.streaming = true;
    stats_.active_streaming = true;

    const size_t packs_per_burst = PacksPerBurst();
    const uint64_t interval_ms = std::max<uint64_t>(
        10, (1000ULL * packs_per_burst) / std::max<uint32_t>(1, config_.fps));

    // Send initial burst immediately for minimal cold-start latency.
    SendNextRtpBurst();

    rtp_timer_ = loop_.RunEvery(interval_ms, [this]() { SendNextRtpBurst(); });

    if (config_.stop_after_ms > 0) {
        stop_after_timer_ = loop_.RunAfter(config_.stop_after_ms, [this]() {
            stop_after_timer_ = 0;
            std::fprintf(stderr, "level=info event=rtp_stopped_by_timer after_ms=%llu\n",
                         static_cast<unsigned long long>(config_.stop_after_ms));
            std::fflush(stderr);
            StopRtpPacing();
        });
    }
}

void GbSimulator::StopRtpPacing() {
    if (rtp_timer_ != 0) {
        loop_.CancelTimer(rtp_timer_);
        rtp_timer_ = 0;
    }
    if (stop_after_timer_ != 0) {
        loop_.CancelTimer(stop_after_timer_);
        stop_after_timer_ = 0;
    }
    media_.streaming = false;
    stats_.active_streaming = false;
}

void GbSimulator::SendNextRtpBurst() {
    if (!media_.active || !media_.streaming || ps_packs_.empty()) return;

    const size_t packs_per_burst = PacksPerBurst();
    const uint32_t ts_step = 90000u / std::max<uint32_t>(1, config_.fps);

    std::vector<std::vector<uint8_t>> burst;
    const int64_t loop_duration_90k = ps_loop_duration_90k_;
    for (size_t k = 0; k < packs_per_burst; ++k) {
        const uint64_t cur_loop = media_.loop_count;
        const auto& base_pack = ps_packs_[media_.pack_cursor];
        media_.pack_cursor = (media_.pack_cursor + 1) % ps_packs_.size();
        if (media_.pack_cursor == 0) {
            ++media_.loop_count;
        }

        const uint8_t* pack_ptr = base_pack.data();
        size_t pack_len = base_pack.size();
        std::vector<uint8_t> shifted_pack;
        if (cur_loop > 0 && loop_duration_90k > 0) {
            shifted_pack = base_pack;
            OffsetPsPackPesTimestamps(shifted_pack, static_cast<int64_t>(cur_loop) * loop_duration_90k);
            pack_ptr = shifted_pack.data();
            pack_len = shifted_pack.size();
        }

        auto pkts = PacketizePsPackToRtp(pack_ptr,
                                         pack_len,
                                         media_.ssrc,
                                         media_.rtp_seq,
                                         media_.rtp_ts,
                                         96,
                                         config_.max_payload_bytes);
        media_.rtp_ts += ts_step;
        for (auto& p : pkts) {
            burst.push_back(std::move(p));
        }
    }

    RtpFaultConfig fault_cfg;
    fault_cfg.reorder_pct = config_.reorder_pct;
    fault_cfg.loss_pct = config_.loss_pct;
    fault_cfg.seed = config_.seed + media_.burst_index++;
    fault_cfg.max_reorder_distance = 4;

    const auto to_send = ApplyDeterministicRtpFaults(std::move(burst), fault_cfg);
    for (const auto& pkt : to_send) {
        if (SendDatagram(rtp_fd_, media_.dst_ip, media_.dst_port, pkt.data(), pkt.size())) {
            ++stats_.rtp_packets_sent;
            stats_.rtp_bytes_sent += pkt.size();
        }
    }
}

bool GbSimulator::SendDatagram(int sock_fd, const std::string& ip, uint16_t port, const void* data, size_t len) {
    if (sock_fd < 0 || !data || len == 0) return false;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (::inet_pton(AF_INET, ip.c_str(), &dst.sin_addr) != 1) return false;
    const ssize_t sent = ::sendto(
        sock_fd, data, len, 0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    return sent == static_cast<ssize_t>(len);
}

std::string GbSimulator::NextBranch() {
    return "z9hG4bKsim" + std::to_string(branch_seq_++);
}

} // namespace gb28181
