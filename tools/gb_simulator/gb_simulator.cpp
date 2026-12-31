#include "gb_simulator.h"

#include "rtp/rfc4571_framer.h"
#include "sim_catalog.h"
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
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace gb28181 {
namespace {

constexpr size_t kMaxCoalesceFrames = 16;
constexpr size_t kMaxCoalesceBytes = 65536;
constexpr uint64_t kSplitSegmentDelayMs = 1;
constexpr size_t kMaxPendingBytes = 1024 * 1024;
constexpr size_t kMaxPendingFrames = 256;
constexpr size_t kBackpressureHighFrames = 64;
constexpr size_t kBackpressureHighBytes = 256 * 1024;
constexpr size_t kBackpressureLowFrames = 32;
constexpr size_t kBackpressureLowBytes = 128 * 1024;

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

std::string BuildSendonlySdp(std::string_view session_id,
                             std::string_view local_ip,
                             uint16_t local_port,
                             uint32_t ssrc,
                             RtpTransportMode transport) {
    std::string sdp;
    sdp += "v=0\r\n";
    sdp += "o=";
    sdp += session_id;
    sdp += " 0 0 IN IP4 ";
    sdp += local_ip;
    sdp += "\r\n";
    sdp += "s=Play\r\n";
    sdp += "c=IN IP4 ";
    sdp += local_ip;
    sdp += "\r\n";
    sdp += "t=0 0\r\n";
    if (transport == RtpTransportMode::TcpPassive) {
        sdp += "m=video 9 TCP/RTP/AVP 96\r\n";
        sdp += "a=sendonly\r\n";
        sdp += "a=rtpmap:96 PS/90000\r\n";
        sdp += "a=setup:active\r\n";
        sdp += "a=connection:new\r\n";
    } else {
        sdp += "m=video ";
        sdp += std::to_string(local_port);
        sdp += " RTP/AVP 96\r\n";
        sdp += "a=sendonly\r\n";
        sdp += "a=rtpmap:96 PS/90000\r\n";
    }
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
        } else if (arg == "--channels") {
            if (!need_val(i, arg, val)) return false;
            if (!ParseUintArg(val, config.channels) || config.channels < 1 ||
                config.channels > kSimMaxChannels) {
                err = "invalid --channels (expected 1..256)";
                return false;
            }
        } else if (arg == "--tcp-framing") {
            if (!need_val(i, arg, val)) return false;
            if (val == "normal") {
                config.tcp_framing = SimTcpFraming::Normal;
            } else if (val == "coalesce") {
                config.tcp_framing = SimTcpFraming::Coalesce;
            } else if (val == "split") {
                config.tcp_framing = SimTcpFraming::Split;
            } else {
                err = "invalid --tcp-framing (expected normal|coalesce|split)";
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

    channels_.clear();
    if (IsSimCatalogEnabled(config_.channels)) {
        channels_ = BuildSimChannels(config_.device_id, config_.channels);
        if (channels_.empty()) {
            if (err) {
                *err = "failed to build simulator channels for --channels " +
                       std::to_string(config_.channels);
            }
            return false;
        }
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
        local_port_ = static_cast<uint16_t>(ntohs(bind_addr.sin_port));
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
        rtp_local_port_ = static_cast<uint16_t>(ntohs(rtp_bind.sin_port));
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
                 "ps_packs=%zu start_seq=%u reorder=%u loss=%u seed=%u no_rtp=%d channels=%u\n",
                 config_.device_id.c_str(),
                 static_cast<unsigned>(local_port_),
                 config_.server_ip.c_str(),
                 static_cast<unsigned>(config_.server_port),
                 ps_packs_.size(),
                 static_cast<unsigned>(config_.start_seq),
                 config_.reorder_pct,
                 config_.loss_pct,
                 config_.seed,
                 config_.no_rtp ? 1 : 0,
                 static_cast<unsigned>(config_.channels));
    std::fflush(stderr);
    return true;
}

void GbSimulator::Stop() {
    if (rtp_timer_ != 0) {
        loop_.CancelTimer(rtp_timer_);
        rtp_timer_ = 0;
    }
    if (stop_after_timer_ != 0) {
        loop_.CancelTimer(stop_after_timer_);
        stop_after_timer_ = 0;
    }
    if (register_retry_timer_ != 0) {
        loop_.CancelTimer(register_retry_timer_);
        register_retry_timer_ = 0;
    }
    if (keepalive_timer_ != 0) {
        loop_.CancelTimer(keepalive_timer_);
        keepalive_timer_ = 0;
    }
    for (auto& kv : sessions_) {
        TcpTxState& t = kv.second.tcp;
        ClearTcpUnit(t);
        std::vector<uint8_t>().swap(t.tx_buf);
        std::deque<TcpPendingUnit>().swap(t.pending);
        t.pending_bytes = 0;
        t.pending_frames = 0;
        if (t.fd >= 0) {
            loop_.DelFd(t.fd);
            ::close(t.fd);
            t.fd = -1;
        }
    }
    sessions_.clear();
    stats_.active_streaming = false;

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
                     "invites=%llu acks=%llu byes=%llu cancels=%llu "
                     "catalog_queries=%llu catalog_responses=%llu "
                     "tcp_connected=%llu tcp_frames_sent=%llu tcp_frames_dropped=%llu "
                     "tcp_dropped_frames_cap=%llu tcp_dropped_bytes_cap=%llu "
                     "tcp_partial_writes=%llu tcp_frames_queued_peak=%llu "
                     "tcp_backpressure_skips=%llu\n",
                     static_cast<unsigned long long>(stats_.rtp_packets_sent),
                     static_cast<unsigned long long>(stats_.rtp_bytes_sent),
                     static_cast<unsigned long long>(stats_.invites_received),
                     static_cast<unsigned long long>(stats_.acks_received),
                     static_cast<unsigned long long>(stats_.byes_received),
                     static_cast<unsigned long long>(stats_.cancels_received),
                     static_cast<unsigned long long>(stats_.catalog_queries_received),
                     static_cast<unsigned long long>(stats_.catalog_responses_sent),
                     static_cast<unsigned long long>(stats_.tcp_sessions_connected),
                     static_cast<unsigned long long>(stats_.tcp_frames_sent),
                     static_cast<unsigned long long>(stats_.tcp_frames_dropped),
                     static_cast<unsigned long long>(stats_.tcp_frames_dropped_by_frames),
                     static_cast<unsigned long long>(stats_.tcp_frames_dropped_by_bytes),
                     static_cast<unsigned long long>(stats_.tcp_partial_writes),
                     static_cast<unsigned long long>(stats_.tcp_frames_queued_peak),
                     static_cast<unsigned long long>(stats_.tcp_backpressure_skips));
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
    } else if (msg.method == "MESSAGE") {
        HandleQueryCatalog(msg, peer);
    }
}

void GbSimulator::HandleQueryCatalog(const SipMessage& msg, const sockaddr_in& peer) {
    // D1: --channels 1 stays v1 and never responds to Catalog queries.
    if (!IsSimCatalogEnabled(config_.channels) || channels_.empty()) {
        return;
    }
    const auto sn = ParseSimCatalogQuerySn(msg.body);
    if (!sn) {
        return;
    }
    ++stats_.catalog_queries_received;

    const std::string ok = BuildSipResponse(msg, 200, "OK");
    ::sendto(fd_, ok.data(), ok.size(), 0,
             reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));

    const auto fragments = BuildSimCatalogFragments(config_.device_id, channels_, *sn);
    const std::string req_uri = "sip:" + config_.server_id + "@" + config_.server_ip + ":" +
                                std::to_string(config_.server_port);
    for (const auto& xml : fragments) {
        ++catalog_cseq_;
        const std::vector<std::pair<std::string, std::string>> headers = {
            {"Via", "SIP/2.0/UDP " + local_ip_ + ":" + std::to_string(local_port_) +
                        ";rport;branch=" + NextBranch()},
            {"From", "<sip:" + config_.device_id + "@" + config_.realm + ">;tag=cat" +
                         std::to_string(catalog_cseq_)},
            {"To", "<sip:" + config_.server_id + "@" + config_.realm + ">"},
            {"Call-ID", "sim-cat-" + config_.device_id + "-" + std::to_string(catalog_cseq_)},
            {"CSeq", std::to_string(catalog_cseq_) + " MESSAGE"},
            {"Content-Type", "Application/MANSCDP+xml"},
            {"Max-Forwards", "70"},
        };
        const std::string req = BuildSipRequest("MESSAGE", req_uri, headers, xml);
        if (SendDatagram(fd_, config_.server_ip, config_.server_port, req.data(), req.size())) {
            ++stats_.catalog_responses_sent;
        }
    }
    std::fprintf(stderr,
                 "level=info event=catalog_responded device_id=%s sn=%u fragments=%zu channels=%zu\n",
                 config_.device_id.c_str(), *sn, fragments.size(), channels_.size());
    std::fflush(stderr);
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
    const auto call_id_opt = msg.GetHeader("call-id");
    if (!call_id_opt) return;
    const std::string call_id(*call_id_opt);

    // Timer A retransmitted INVITE for the already-active dialog: re-send 200 OK with the
    // same to_tag/ssrc without tearing down active RTP streaming.
    auto existing = sessions_.find(call_id);
    if (existing != sessions_.end()) {
        const MediaSession& s = existing->second;
        const std::string sdp_id = (config_.channels >= 2) ? s.channel_id : config_.device_id;
        const std::string resp_sdp =
            BuildSendonlySdp(sdp_id, local_ip_, rtp_local_port_, s.ssrc, s.transport);
        const std::vector<std::pair<std::string, std::string>> extra = {
            {"Contact", "<sip:" + config_.device_id + "@" + local_ip_ + ":" +
                            std::to_string(local_port_) + ">"},
            {"Content-Type", "application/sdp"},
        };
        const std::string resp = BuildSipResponse(msg, 200, "OK", extra, resp_sdp, s.to_tag);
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

    std::string channel_id = config_.device_id;
    const auto uri_user = ExtractUriUser(msg.request_uri);
    if (uri_user && !uri_user->empty()) {
        channel_id = *uri_user;
    }

    // A new call_id for the same channel replaces the previous session and its TCP fd.
    std::string stale_call_id;
    for (const auto& kv : sessions_) {
        if (kv.second.channel_id == channel_id) {
            stale_call_id = kv.first;
            break;
        }
    }
    if (!stale_call_id.empty()) {
        RemoveSession(stale_call_id);
    }

    if (sessions_.size() >= static_cast<size_t>(kSimMaxChannels)) {
        const std::string resp = BuildSipResponse(msg, 503, "Service Unavailable");
        ::sendto(fd_, resp.data(), resp.size(), 0,
                 reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
        return;
    }

    MediaSession session;
    session.active = true;
    session.call_id = call_id;
    session.channel_id = channel_id;
    session.to_tag = "simto" + std::to_string(to_tag_seq_++);
    session.dst_ip = sdp.ip;
    session.dst_port = sdp.port;
    session.transport = sdp.transport;
    session.ssrc = sdp.has_ssrc ? sdp.ssrc : 100000001u;
    session.rtp_seq = config_.start_seq;

    const std::string sdp_id = (config_.channels >= 2) ? session.channel_id : config_.device_id;
    const std::string resp_sdp =
        BuildSendonlySdp(sdp_id, local_ip_, rtp_local_port_, session.ssrc, session.transport);
    const std::vector<std::pair<std::string, std::string>> extra = {
        {"Contact", "<sip:" + config_.device_id + "@" + local_ip_ + ":" +
                        std::to_string(local_port_) + ">"},
        {"Content-Type", "application/sdp"},
    };
    const std::string resp = BuildSipResponse(msg, 200, "OK", extra, resp_sdp, session.to_tag);
    ::sendto(fd_, resp.data(), resp.size(), 0,
             reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));

    std::fprintf(stderr,
                 "level=info event=invite_ok call_id=%s channel_id=%s transport=%s dst=%s:%u ssrc=%u\n",
                 session.call_id.c_str(),
                 session.channel_id.c_str(),
                 RtpTransportModeName(session.transport),
                 session.dst_ip.c_str(),
                 static_cast<unsigned>(session.dst_port),
                 session.ssrc);
    std::fflush(stderr);
    sessions_.emplace(call_id, std::move(session));
}

void GbSimulator::HandleAck(const SipMessage& msg) {
    const auto call_id_opt = msg.GetHeader("call-id");
    if (!call_id_opt) return;
    const std::string call_id(*call_id_opt);
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;

    ++stats_.acks_received;
    std::fprintf(stderr, "level=info event=ack_received call_id=%s no_rtp=%d\n",
                 call_id.c_str(), config_.no_rtp ? 1 : 0);
    std::fflush(stderr);

    if (config_.no_rtp) return;
    MediaSession& session = it->second;
    if (session.transport == RtpTransportMode::TcpPassive) {
        if (!session.streaming && !session.tcp.connected && !session.tcp.connecting &&
            session.tcp.fd < 0) {
            ConnectTcpSession(call_id);
        }
        return;
    }
    if (!session.streaming) {
        StartSessionStreaming(call_id);
    }
}

void GbSimulator::HandleByeOrCancel(const SipMessage& msg, const sockaddr_in& peer, bool is_cancel) {
    const auto call_id_opt = msg.GetHeader("call-id");
    if (is_cancel) {
        ++stats_.cancels_received;
    } else {
        ++stats_.byes_received;
    }

    std::string call_id;
    std::string channel_id;
    if (call_id_opt) {
        call_id.assign(*call_id_opt);
        auto it = sessions_.find(call_id);
        if (it != sessions_.end()) {
            channel_id = it->second.channel_id;
            RemoveSession(call_id);
        }
    }

    const std::string resp = BuildSipResponse(msg, 200, "OK");
    ::sendto(fd_, resp.data(), resp.size(), 0,
             reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));

    std::fprintf(stderr, "level=info event=%s call_id=%s channel_id=%s\n",
                 is_cancel ? "cancel_received" : "bye_received",
                 call_id.c_str(),
                 channel_id.c_str());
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

bool GbSimulator::HasAnyStreaming() const {
    for (const auto& kv : sessions_) {
        if (kv.second.streaming) return true;
    }
    return false;
}

void GbSimulator::RecomputeActiveStreaming() {
    const bool any = HasAnyStreaming();
    stats_.active_streaming = any;
    if (any) return;
    if (rtp_timer_ != 0) {
        loop_.CancelTimer(rtp_timer_);
        rtp_timer_ = 0;
    }
    if (stop_after_timer_ != 0) {
        loop_.CancelTimer(stop_after_timer_);
        stop_after_timer_ = 0;
    }
}

void GbSimulator::EnsureRtpTimer() {
    if (rtp_timer_ != 0 || ps_packs_.empty()) return;
    const size_t packs_per_burst = PacksPerBurst();
    if (packs_per_burst == 0) return;
    const uint64_t interval_ms = std::max<uint64_t>(
        10, (1000ULL * packs_per_burst) / std::max<uint32_t>(1, config_.fps));
    rtp_timer_ = loop_.RunEvery(interval_ms, [this]() { OnRtpTick(); });
}

void GbSimulator::StartSessionStreaming(const std::string& call_id) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end() || it->second.streaming || ps_packs_.empty()) return;
    it->second.streaming = true;
    stats_.active_streaming = true;
    EnsureRtpTimer();

    if (config_.stop_after_ms > 0 && stop_after_timer_ == 0) {
        stop_after_timer_ = loop_.RunAfter(config_.stop_after_ms, [this]() {
            stop_after_timer_ = 0;
            std::fprintf(stderr, "level=info event=rtp_stopped_by_timer after_ms=%llu\n",
                         static_cast<unsigned long long>(config_.stop_after_ms));
            std::fflush(stderr);
            StopAllPacing();
        });
    }

    auto again = sessions_.find(call_id);
    if (again != sessions_.end()) {
        SendNextRtpBurst(again->second);
    }
}

void GbSimulator::StopAllPacing() {
    for (auto& kv : sessions_) {
        kv.second.streaming = false;
    }
    if (rtp_timer_ != 0) {
        loop_.CancelTimer(rtp_timer_);
        rtp_timer_ = 0;
    }
    stats_.active_streaming = false;
}

void GbSimulator::OnRtpTick() {
    std::vector<std::string> active_ids;
    active_ids.reserve(sessions_.size());
    for (const auto& kv : sessions_) {
        if (kv.second.streaming) active_ids.push_back(kv.first);
    }
    for (const auto& call_id : active_ids) {
        auto it = sessions_.find(call_id);
        if (it == sessions_.end() || !it->second.streaming) continue;
        TcpTxState& t = it->second.tcp;
        // Source-side backpressure with hysteresis: pause generating a session's burst when its
        // queued backlog is high, resume only after the queue drains below the low watermark.
        // Skipping here leaves PS cursor, RTP seq/ts and fault seed untouched (slow, not lossy).
        if (t.backpressured) {
            if (t.pending_frames < kBackpressureLowFrames &&
                t.pending_bytes < kBackpressureLowBytes) {
                t.backpressured = false;
                std::fprintf(stderr,
                             "level=info event=tcp_backpressure call_id=%s state=resumed "
                             "pending_frames=%zu pending_bytes=%zu\n",
                             call_id.c_str(), t.pending_frames, t.pending_bytes);
                std::fflush(stderr);
            } else {
                ++stats_.tcp_backpressure_skips;
                continue;
            }
        } else {
            size_t next_frames = 0;
            size_t next_bytes = 0;
            if (it->second.transport == RtpTransportMode::TcpPassive && t.pending_frames > 0 &&
                !ps_packs_.empty()) {
                const size_t packs_per_burst = PacksPerBurst();
                const size_t max_payload = std::max<size_t>(1, config_.max_payload_bytes);
                for (size_t k = 0; k < packs_per_burst; ++k) {
                    const size_t sz =
                        ps_packs_[(it->second.pack_cursor + k) % ps_packs_.size()].size();
                    const size_t f = (sz == 0) ? 1 : ((sz + max_payload - 1) / max_payload);
                    next_frames += f;
                    next_bytes += sz + f * 14;  // 2B RFC 4571 length + 12B RTP header
                }
            }
            if (t.pending_frames >= kBackpressureHighFrames ||
                t.pending_bytes >= kBackpressureHighBytes ||
                (t.pending_frames > 0 &&
                 (t.pending_frames + next_frames > kMaxPendingFrames ||
                  t.pending_bytes + next_bytes > kMaxPendingBytes))) {
                t.backpressured = true;
                ++stats_.tcp_backpressure_skips;
                std::fprintf(stderr,
                             "level=info event=tcp_backpressure call_id=%s state=paused "
                             "pending_frames=%zu pending_bytes=%zu\n",
                             call_id.c_str(), t.pending_frames, t.pending_bytes);
                std::fflush(stderr);
                continue;
            }
        }
        SendNextRtpBurst(it->second);
    }
}

void GbSimulator::SendNextRtpBurst(MediaSession& session) {
    if (!session.active || !session.streaming || ps_packs_.empty()) return;

    const std::string call_id = session.call_id;
    const RtpTransportMode transport = session.transport;
    const std::string dst_ip = session.dst_ip;
    const uint16_t dst_port = session.dst_port;

    const size_t packs_per_burst = PacksPerBurst();
    const uint32_t ts_step = 90000u / std::max<uint32_t>(1, config_.fps);

    std::vector<std::vector<uint8_t>> burst;
    const int64_t loop_duration_90k = ps_loop_duration_90k_;
    for (size_t k = 0; k < packs_per_burst; ++k) {
        const uint64_t cur_loop = session.loop_count;
        const auto& base_pack = ps_packs_[session.pack_cursor];
        session.pack_cursor = (session.pack_cursor + 1) % ps_packs_.size();
        if (session.pack_cursor == 0) {
            ++session.loop_count;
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
                                         session.ssrc,
                                         session.rtp_seq,
                                         session.rtp_ts,
                                         96,
                                         config_.max_payload_bytes);
        session.rtp_ts += ts_step;
        for (auto& p : pkts) {
            burst.push_back(std::move(p));
        }
    }

    RtpFaultConfig fault_cfg;
    fault_cfg.reorder_pct = config_.reorder_pct;
    fault_cfg.loss_pct = config_.loss_pct;
    fault_cfg.seed = config_.seed + session.burst_index++;
    fault_cfg.max_reorder_distance = 4;

    const auto to_send = ApplyDeterministicRtpFaults(std::move(burst), fault_cfg);
    if (transport == RtpTransportMode::Udp) {
        for (const auto& pkt : to_send) {
            if (SendDatagram(rtp_fd_, dst_ip, dst_port, pkt.data(), pkt.size())) {
                ++stats_.rtp_packets_sent;
                stats_.rtp_bytes_sent += pkt.size();
            }
        }
        return;
    }

    if (config_.tcp_framing == SimTcpFraming::Coalesce) {
        std::vector<uint8_t> batch;
        size_t batch_frames = 0;
        size_t batch_rtp_bytes = 0;
        for (const auto& pkt : to_send) {
            std::vector<uint8_t> frame = BuildRfc4571Frame(pkt.data(), pkt.size());
            if (frame.empty()) continue;
            if (batch_frames > 0 &&
                (batch_frames >= kMaxCoalesceFrames ||
                 batch.size() + frame.size() > kMaxCoalesceBytes)) {
                QueueTcpUnit(call_id, std::move(batch), batch_frames, batch_rtp_bytes);
                batch = std::vector<uint8_t>();
                batch_frames = 0;
                batch_rtp_bytes = 0;
            }
            batch.insert(batch.end(), frame.begin(), frame.end());
            ++batch_frames;
            batch_rtp_bytes += pkt.size();
        }
        if (batch_frames > 0) {
            QueueTcpUnit(call_id, std::move(batch), batch_frames, batch_rtp_bytes);
        }
        return;
    }

    for (const auto& pkt : to_send) {
        QueueTcpFrame(call_id, pkt);
    }
}

void GbSimulator::QueueTcpFrame(const std::string& call_id, const std::vector<uint8_t>& rtp_pkt) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;
    std::vector<uint8_t> frame = BuildRfc4571Frame(rtp_pkt.data(), rtp_pkt.size());
    if (frame.empty()) return;
    QueueTcpUnit(call_id, std::move(frame), 1, rtp_pkt.size());
}

void GbSimulator::QueueTcpUnit(const std::string& call_id,
                               std::vector<uint8_t> unit,
                               size_t frames,
                               size_t rtp_bytes) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;
    TcpTxState& t = it->second.tcp;
    if (!t.connected || t.fd < 0) {
        stats_.tcp_frames_dropped += frames;
        return;
    }
    const bool hit_bytes = (t.pending_bytes + unit.size() > kMaxPendingBytes);
    const bool hit_frames = (t.pending_frames + frames > kMaxPendingFrames);
    if (hit_bytes || hit_frames) {
        stats_.tcp_frames_dropped += frames;
        if (hit_frames) {
            stats_.tcp_frames_dropped_by_frames += frames;
        }
        if (hit_bytes) {
            stats_.tcp_frames_dropped_by_bytes += frames;
        }
        const char* limit_kind =
            (hit_frames && hit_bytes) ? "both" : (hit_frames ? "frames" : "bytes");
        std::fprintf(stderr,
                     "level=warn event=tcp_queue_drop call_id=%s limit=%s dropped=%zu "
                     "pending_frames=%zu max_frames=%zu pending_bytes=%zu max_bytes=%zu\n",
                     call_id.c_str(), limit_kind, frames, t.pending_frames, kMaxPendingFrames,
                     t.pending_bytes, kMaxPendingBytes);
        std::fflush(stderr);
        return;
    }
    TcpPendingUnit pending_unit;
    pending_unit.bytes = std::move(unit);
    pending_unit.frames = frames;
    pending_unit.rtp_bytes = rtp_bytes;
    t.pending_bytes += pending_unit.bytes.size();
    t.pending_frames += pending_unit.frames;
    if (t.pending_frames > stats_.tcp_frames_queued_peak) {
        stats_.tcp_frames_queued_peak = t.pending_frames;
    }
    t.pending.push_back(std::move(pending_unit));
    PumpTcpTx(call_id, false);
}

void GbSimulator::ClearTcpUnit(TcpTxState& t) {
    if (t.split_timer != 0) {
        loop_.CancelTimer(t.split_timer);
        t.split_timer = 0;
    }
    t.tx_buf.clear();
    t.tx_offset = 0;
    t.tx_segment_end = 0;
    t.tx_unit_frames = 0;
    t.tx_unit_rtp_bytes = 0;
    t.partial = false;
}

void GbSimulator::FinishTcpUnit(const std::string& call_id) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;
    TcpTxState& t = it->second.tcp;
    stats_.tcp_frames_sent += t.tx_unit_frames;
    stats_.rtp_packets_sent += t.tx_unit_frames;
    stats_.rtp_bytes_sent += t.tx_unit_rtp_bytes;
    ClearTcpUnit(t);
    UpdateTcpInterest(call_id);
}

void GbSimulator::UpdateTcpInterest(const std::string& call_id) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;
    TcpTxState& t = it->second.tcp;
    if (t.fd < 0 || !t.connected) return;
    uint32_t events = EPOLLIN | EPOLLRDHUP;
    if (t.partial) {
        events |= EPOLLOUT;
    }
    loop_.ModFd(t.fd, events);
}

void GbSimulator::ScheduleSplitNext(const std::string& call_id) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;
    TcpTxState& t = it->second.tcp;
    if (t.tx_buf.empty() || t.tx_offset >= t.tx_buf.size() || t.split_timer != 0) return;
    t.tx_segment_end = (t.tx_offset <= 1)
                           ? std::min<size_t>(2, t.tx_buf.size())
                           : t.tx_buf.size();
    t.split_timer = loop_.RunAfter(kSplitSegmentDelayMs, [this, call_id]() {
        auto session_it = sessions_.find(call_id);
        if (session_it == sessions_.end()) return;
        session_it->second.tcp.split_timer = 0;
        PumpTcpTx(call_id, true);
    });
}

void GbSimulator::PumpTcpTx(const std::string& call_id, bool wakeup) {
    // Single FIFO driver for normal/coalesce/split: start the in-flight unit from the queue head
    // and keep advancing until the queue is empty, a unit is partially sent (EPOLLOUT), a split
    // segment waits on its 1ms timer, a zero-byte EAGAIN drops the current unit, or an error closes
    // the session. No recursion: each completed unit continues the loop immediately.
    // wakeup=false is used after enqueueing: if a unit is already in flight (partial/EPOLLOUT or
    // split segment timer), leave it alone and only queue the new units. wakeup=true comes from
    // EPOLLOUT or the split timer and is allowed to advance the in-flight unit.
    bool can_flush = wakeup;
    for (;;) {
        auto it = sessions_.find(call_id);
        if (it == sessions_.end()) return;
        TcpTxState& t = it->second.tcp;
        if (!t.connected || t.fd < 0) return;

        if (t.tx_buf.empty()) {
            if (t.partial || t.split_timer != 0) return;
            if (t.pending.empty()) {
                UpdateTcpInterest(call_id);
                return;
            }
            TcpPendingUnit next = std::move(t.pending.front());
            t.pending.pop_front();
            t.pending_bytes -= next.bytes.size();
            t.pending_frames -= next.frames;
            t.tx_buf = std::move(next.bytes);
            t.tx_offset = 0;
            t.tx_unit_frames = next.frames;
            t.tx_unit_rtp_bytes = next.rtp_bytes;
            t.partial = false;
            if (config_.tcp_framing == SimTcpFraming::Split) {
                t.tx_segment_end = std::min<size_t>(1, t.tx_buf.size());
            } else {
                t.tx_segment_end = t.tx_buf.size();
            }
            can_flush = true;
        } else if (!can_flush) {
            return;
        }

        can_flush = true;
        if (!FlushTcpPending(call_id)) {
            return;
        }
    }
}

bool GbSimulator::FlushTcpPending(const std::string& call_id) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return false;
    MediaSession& session = it->second;
    TcpTxState& t = session.tcp;
    if (!t.connected || t.fd < 0) return false;

    while (!t.tx_buf.empty() && t.tx_offset < t.tx_buf.size()) {
        const size_t send_end = (t.tx_segment_end == 0)
                                    ? t.tx_buf.size()
                                    : std::min(t.tx_segment_end, t.tx_buf.size());
        if (t.tx_offset >= send_end) {
            if (t.tx_offset >= t.tx_buf.size()) {
                FinishTcpUnit(call_id);
                return true;
            }
            if (config_.tcp_framing == SimTcpFraming::Split) {
                t.partial = false;
                UpdateTcpInterest(call_id);
                ScheduleSplitNext(call_id);
                return false;
            }
            t.tx_segment_end = t.tx_buf.size();
            continue;
        }

        const size_t to_send = send_end - t.tx_offset;
        ssize_t n = 0;
        do {
            n = ::send(t.fd, t.tx_buf.data() + t.tx_offset, to_send, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);

        if (n > 0) {
            t.tx_offset += static_cast<size_t>(n);
            if (t.tx_offset >= t.tx_buf.size()) {
                FinishTcpUnit(call_id);
                return true;
            }
            if (config_.tcp_framing == SimTcpFraming::Split && t.tx_offset >= send_end) {
                t.partial = false;
                UpdateTcpInterest(call_id);
                ScheduleSplitNext(call_id);
                return false;
            }
            if (t.tx_offset < send_end) {
                t.partial = true;
                ++stats_.tcp_partial_writes;
                UpdateTcpInterest(call_id);
                return false;
            }
            continue;
        }
        const int send_errno = errno;
        if (n < 0 && (send_errno == EAGAIN || send_errno == EWOULDBLOCK)) {
            if (t.tx_offset == 0) {
                // No byte of this unit was written yet: drop the whole unit and count its frames.
                // Return without draining the queue again in this same call (Q1): the queued
                // units stay FIFO and are retried on the next pacing tick / writable event.
                stats_.tcp_frames_dropped += t.tx_unit_frames;
                ClearTcpUnit(t);
                UpdateTcpInterest(call_id);
            } else {
                // Part of the unit is already on the wire: keep the tail and wait for EPOLLOUT.
                t.partial = true;
                UpdateTcpInterest(call_id);
            }
            return false;
        }
        const bool peer_close_race = n < 0 && (send_errno == EPIPE || send_errno == ECONNRESET ||
                                               send_errno == ECONNABORTED || send_errno == ENOTCONN);
        if (peer_close_race) {
            // Gateway Close() stops the TCP receiver before sending BYE; our send() may observe
            // EPIPE/ECONNRESET before the TCP RDHUP/BYE is processed. This is normal teardown.
            std::fprintf(stderr,
                         "level=info event=tcp_session_closed call_id=%s reason=peer_closed_send "
                         "errno=%d\n",
                         call_id.c_str(), send_errno);
        } else if (n == 0) {
            std::fprintf(stderr,
                         "level=warn event=tcp_session_closed call_id=%s reason=send_zero\n",
                         call_id.c_str());
        } else {
            std::fprintf(stderr,
                         "level=warn event=tcp_session_closed call_id=%s reason=send_error errno=%d\n",
                         call_id.c_str(), send_errno);
        }
        std::fflush(stderr);
        RemoveSession(call_id);
        return false;
    }
    if (!t.tx_buf.empty()) {
        FinishTcpUnit(call_id);
        return true;
    }
    return false;
}

void GbSimulator::ConnectTcpSession(const std::string& call_id) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;
    MediaSession& session = it->second;
    if (session.tcp.fd >= 0 || session.tcp.connected || session.tcp.connecting) return;

    const std::string dst_ip = session.dst_ip;
    const uint16_t dst_port = session.dst_port;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(dst_port);
    if (::inet_pton(AF_INET, dst_ip.c_str(), &dst.sin_addr) != 1) {
        ++stats_.tcp_connect_failed;
        std::fprintf(stderr, "level=warn event=tcp_connect_failed call_id=%s detail=bad_dst\n",
                     call_id.c_str());
        std::fflush(stderr);
        RemoveSession(call_id);
        return;
    }

    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        ++stats_.tcp_connect_failed;
        std::fprintf(stderr, "level=warn event=tcp_connect_failed call_id=%s errno=%d\n",
                     call_id.c_str(), errno);
        std::fflush(stderr);
        RemoveSession(call_id);
        return;
    }
    const int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    session.tcp.fd = fd;

    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    if (rc == 0) {
        session.tcp.connected = true;
        session.tcp.connecting = false;
        if (!loop_.AddFd(fd, EPOLLIN | EPOLLRDHUP,
                         [this, call_id](uint32_t events) { OnTcpEvent(call_id, events); })) {
            ++stats_.tcp_connect_failed;
            RemoveSession(call_id);
            return;
        }
        ++stats_.tcp_sessions_connected;
        std::fprintf(stderr, "level=info event=tcp_connected call_id=%s peer=%s:%u\n",
                     call_id.c_str(), dst_ip.c_str(), static_cast<unsigned>(dst_port));
        std::fflush(stderr);
        StartSessionStreaming(call_id);
        return;
    }
    if (errno == EINPROGRESS) {
        session.tcp.connecting = true;
        if (!loop_.AddFd(fd, EPOLLOUT | EPOLLRDHUP,
                         [this, call_id](uint32_t events) { OnTcpEvent(call_id, events); })) {
            ++stats_.tcp_connect_failed;
            RemoveSession(call_id);
        }
        return;
    }
    const int err = errno;
    ++stats_.tcp_connect_failed;
    std::fprintf(stderr, "level=warn event=tcp_connect_failed call_id=%s errno=%d\n",
                 call_id.c_str(), err);
    std::fflush(stderr);
    RemoveSession(call_id);
}

void GbSimulator::OnTcpEvent(const std::string& call_id, uint32_t events) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;
    MediaSession& session = it->second;
    TcpTxState& t = session.tcp;
    if (t.fd < 0) return;

    if (t.connecting) {
        if ((events & (EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLRDHUP)) == 0) return;
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        int err = 0;
        if (::getsockopt(t.fd, SOL_SOCKET, SO_ERROR, &so_error, &len) != 0) {
            err = errno != 0 ? errno : EIO;
        } else {
            err = so_error;
        }
        if (err != 0) {
            ++stats_.tcp_connect_failed;
            std::fprintf(stderr, "level=warn event=tcp_connect_failed call_id=%s errno=%d\n",
                         call_id.c_str(), err);
            std::fflush(stderr);
            RemoveSession(call_id);
            return;
        }
        t.connecting = false;
        t.connected = true;
        if (!loop_.ModFd(t.fd, EPOLLIN | EPOLLRDHUP)) {
            RemoveSession(call_id);
            return;
        }
        ++stats_.tcp_sessions_connected;
        std::fprintf(stderr, "level=info event=tcp_connected call_id=%s peer=%s:%u\n",
                     call_id.c_str(), session.dst_ip.c_str(),
                     static_cast<unsigned>(session.dst_port));
        std::fflush(stderr);
        StartSessionStreaming(call_id);
        return;
    }

    if (events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
        std::fprintf(stderr, "level=info event=tcp_session_closed call_id=%s reason=peer_closed\n",
                     call_id.c_str());
        std::fflush(stderr);
        RemoveSession(call_id);
        return;
    }
    if (events & EPOLLIN) {
        char probe = 0;
        const ssize_t n = ::recv(t.fd, &probe, 1, MSG_PEEK);
        if (n == 0) {
            std::fprintf(stderr, "level=info event=tcp_session_closed call_id=%s reason=peer_fin\n",
                         call_id.c_str());
            std::fflush(stderr);
            RemoveSession(call_id);
            return;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            std::fprintf(stderr, "level=warn event=tcp_session_closed call_id=%s reason=recv_error\n",
                         call_id.c_str());
            std::fflush(stderr);
            RemoveSession(call_id);
            return;
        }
    }
    if (events & EPOLLOUT) {
        PumpTcpTx(call_id, true);
    }
}

void GbSimulator::RemoveSession(const std::string& call_id) {
    auto it = sessions_.find(call_id);
    if (it == sessions_.end()) return;
    MediaSession& session = it->second;
    session.streaming = false;
    // Cleanup order: cancel split timer -> release in-flight/queued bytes -> DelFd -> close.
    ClearTcpUnit(session.tcp);
    std::vector<uint8_t>().swap(session.tcp.tx_buf);
    std::deque<TcpPendingUnit>().swap(session.tcp.pending);
    session.tcp.pending_bytes = 0;
    session.tcp.pending_frames = 0;
    if (session.tcp.fd >= 0) {
        loop_.DelFd(session.tcp.fd);
        ::close(session.tcp.fd);
        session.tcp.fd = -1;
    }
    sessions_.erase(it);
    RecomputeActiveStreaming();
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
