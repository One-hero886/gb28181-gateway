#include "rtsp/rtsp_codec.h"

#include "common/url_utils.h"
#include "sip/sip_message.h"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace gb28181 {
namespace {

constexpr size_t kMaxInterleavedRtpBytes = 65535u;

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) {
            return false;
        }
    }
    return true;
}

bool StartsWithIgnoreCase(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && EqualsIgnoreCase(s.substr(0, prefix.size()), prefix);
}

std::string_view TrimOws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return s;
}

std::string_view StripOptionalQuotes(std::string_view s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

bool IsValidMethod(std::string_view m) {
    if (m.empty() || m.front() < 'A' || m.front() > 'Z') {
        return false;
    }
    for (char c : m) {
        if (!((c >= 'A' && c <= 'Z') || c == '_')) {
            return false;
        }
    }
    return true;
}

bool ParseUint64(std::string_view s, uint64_t& out) {
    if (s.empty()) {
        return false;
    }
    uint64_t val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (val > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
            return false;
        }
        val = val * 10u + digit;
    }
    out = val;
    return true;
}

bool ParseRangePair(std::string_view val, uint64_t min_val, uint64_t max_val,
                    uint64_t& first, uint64_t& second) {
    const size_t dash = val.find('-');
    if (dash == std::string_view::npos) {
        // Single value implies (first, first + 1); reject upper bound to avoid RTP/RTCP collision.
        if (!ParseUint64(val, first) || first < min_val || first >= max_val) {
            return false;
        }
        second = first + 1u;
        return true;
    }
    const std::string_view a = val.substr(0, dash);
    const std::string_view b = val.substr(dash + 1);
    if (!ParseUint64(a, first) || !ParseUint64(b, second)) {
        return false;
    }
    if (first < min_val || first > max_val || second < min_val || second > max_val) {
        return false;
    }
    if (second <= first) {
        return false;
    }
    return true;
}

std::optional<RtspTransportSpec> ParseSingleTransportProposal(std::string_view proposal) {
    proposal = TrimOws(proposal);
    if (proposal.empty()) {
        return std::nullopt;
    }

    const size_t first_semi = proposal.find(';');
    const std::string_view proto = TrimOws(
        first_semi == std::string_view::npos ? proposal : proposal.substr(0, first_semi));
    std::string_view rest =
        first_semi == std::string_view::npos ? std::string_view{} : proposal.substr(first_semi + 1);

    bool is_tcp = false;
    if (EqualsIgnoreCase(proto, "RTP/AVP/TCP")) {
        is_tcp = true;
    } else if (EqualsIgnoreCase(proto, "RTP/AVP") || EqualsIgnoreCase(proto, "RTP/AVP/UDP")) {
        is_tcp = false;
    } else {
        return std::nullopt;
    }

    RtspTransportSpec spec;
    spec.kind = is_tcp ? RtspTransportKind::TcpInterleaved : RtspTransportKind::UdpUnicast;
    bool has_client_port = false;

    while (!rest.empty()) {
        const size_t semi = rest.find(';');
        const std::string_view param = TrimOws(
            semi == std::string_view::npos ? rest : rest.substr(0, semi));
        rest = (semi == std::string_view::npos) ? std::string_view{} : rest.substr(semi + 1);
        if (param.empty()) {
            continue;
        }
        const size_t eq = param.find('=');
        const std::string_view key = TrimOws(
            eq == std::string_view::npos ? param : param.substr(0, eq));
        const std::string_view val =
            eq == std::string_view::npos ? std::string_view{} : TrimOws(param.substr(eq + 1));

        if (EqualsIgnoreCase(key, "multicast")) {
            return std::nullopt;
        }
        if (EqualsIgnoreCase(key, "mode")) {
            if (eq == std::string_view::npos ||
                !EqualsIgnoreCase(StripOptionalQuotes(val), "PLAY")) {
                return std::nullopt;
            }
        } else if (EqualsIgnoreCase(key, "interleaved")) {
            if (!is_tcp || eq == std::string_view::npos) {
                return std::nullopt;
            }
            uint64_t a = 0, b = 0;
            if (!ParseRangePair(val, 0, 255, a, b)) {
                return std::nullopt;
            }
            spec.interleaved_rtp_ch = static_cast<uint8_t>(a);
            spec.interleaved_rtcp_ch = static_cast<uint8_t>(b);
        } else if (EqualsIgnoreCase(key, "client_port")) {
            if (is_tcp || eq == std::string_view::npos) {
                return std::nullopt;
            }
            uint64_t a = 0, b = 0;
            if (!ParseRangePair(val, 1, 65535, a, b)) {
                return std::nullopt;
            }
            spec.client_rtp_port = static_cast<uint16_t>(a);
            spec.client_rtcp_port = static_cast<uint16_t>(b);
            has_client_port = true;
        }
    }

    if (!is_tcp && !has_client_port) {
        return std::nullopt;
    }
    return spec;
}

} // namespace

std::optional<std::string_view> RtspRequest::GetHeader(std::string_view name) const {
    for (const auto& kv : headers) {
        if (EqualsIgnoreCase(kv.first, name)) {
            return kv.second;
        }
    }
    return std::nullopt;
}

RtspParseStatus ParseRtspRequest(std::string_view buf,
                                 RtspRequest& out,
                                 size_t& consumed,
                                 size_t max_header_bytes,
                                 size_t max_body_bytes) {
    consumed = 0;
    out = RtspRequest{};

    const std::string_view header_window = buf.substr(0, std::min(buf.size(), max_header_bytes));
    const size_t end_pos = header_window.find("\r\n\r\n");
    if (end_pos == std::string_view::npos) {
        if (buf.size() >= max_header_bytes) {
            return RtspParseStatus::TooLarge;
        }
        if (header_window.find('\0') != std::string_view::npos) {
            return RtspParseStatus::Invalid;
        }
        return RtspParseStatus::Incomplete;
    }

    const size_t header_total = end_pos + 4u;
    const std::string_view header_block = header_window.substr(0, end_pos);
    if (header_block.find('\0') != std::string_view::npos) {
        return RtspParseStatus::Invalid;
    }

    const size_t line_end = header_block.find("\r\n");
    const std::string_view req_line =
        (line_end == std::string_view::npos) ? header_block : header_block.substr(0, line_end);

    const size_t sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) {
        return RtspParseStatus::Invalid;
    }
    const size_t sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || sp2 == sp1 + 1 ||
        req_line.find(' ', sp2 + 1) != std::string_view::npos) {
        return RtspParseStatus::Invalid;
    }

    const std::string_view method = req_line.substr(0, sp1);
    const std::string_view uri = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string_view version = req_line.substr(sp2 + 1);

    if (!IsValidMethod(method) || uri.empty() || version != "RTSP/1.0") {
        return RtspParseStatus::Invalid;
    }
    for (char c : uri) {
        if (IsAsciiCtl(c)) {
            return RtspParseStatus::Invalid;
        }
    }

    RtspRequest parsed;
    parsed.method.assign(method.data(), method.size());
    parsed.uri.assign(uri.data(), uri.size());
    parsed.version.assign(version.data(), version.size());

    size_t content_length = 0;
    bool has_content_length = false;

    if (line_end != std::string_view::npos) {
        size_t pos = line_end + 2u;
        while (pos < header_block.size()) {
            const size_t next = header_block.find("\r\n", pos);
            const std::string_view line = (next == std::string_view::npos)
                                              ? header_block.substr(pos)
                                              : header_block.substr(pos, next - pos);
            pos = (next == std::string_view::npos) ? header_block.size() : next + 2u;

            const size_t colon = line.find(':');
            if (colon == std::string_view::npos || colon == 0) {
                return RtspParseStatus::Invalid;
            }
            const std::string_view name = line.substr(0, colon);
            for (char c : name) {
                if (!IsHeaderNameChar(c)) {
                    return RtspParseStatus::Invalid;
                }
            }
            const std::string_view val = TrimOws(line.substr(colon + 1));
            for (char c : val) {
                if (IsAsciiCtl(c) && c != '\t') {
                    return RtspParseStatus::Invalid;
                }
            }

            parsed.headers.emplace_back(std::string(name), std::string(val));

            if (EqualsIgnoreCase(name, "CSeq")) {
                uint64_t v = 0;
                if (!ParseUint64(val, v) || v > std::numeric_limits<uint32_t>::max()) {
                    return RtspParseStatus::Invalid;
                }
                parsed.cseq = static_cast<uint32_t>(v);
            } else if (EqualsIgnoreCase(name, "Content-Length")) {
                uint64_t cl = 0;
                if (!ParseUint64(val, cl)) {
                    return RtspParseStatus::Invalid;
                }
                if (cl > max_body_bytes) {
                    return RtspParseStatus::TooLarge;
                }
                if (has_content_length && content_length != static_cast<size_t>(cl)) {
                    return RtspParseStatus::Invalid;
                }
                content_length = static_cast<size_t>(cl);
                has_content_length = true;
            } else if (EqualsIgnoreCase(name, "Session")) {
                const size_t semi = val.find(';');
                const std::string_view sid = TrimOws(
                    semi == std::string_view::npos ? val : val.substr(0, semi));
                parsed.session.assign(sid.data(), sid.size());
            } else if (EqualsIgnoreCase(name, "Transport")) {
                if (!parsed.transport.empty()) {
                    parsed.transport += ", ";
                }
                parsed.transport.append(val.data(), val.size());
            }
        }
    }

    if (buf.size() - header_total < content_length) {
        return RtspParseStatus::Incomplete;
    }

    if (content_length > 0) {
        const std::string_view body_view = buf.substr(header_total, content_length);
        parsed.body.assign(body_view.data(), body_view.size());
    }

    out = std::move(parsed);
    consumed = header_total + content_length;
    return RtspParseStatus::Complete;
}

RtspParseStatus TryConsumeRtspInterleaved(std::string_view buf,
                                          uint8_t& channel,
                                          std::string_view& payload,
                                          size_t& consumed) {
    channel = 0;
    payload = {};
    consumed = 0;
    if (buf.empty() || buf[0] != '$') {
        return RtspParseStatus::Invalid;
    }
    if (buf.size() < 4u) {
        return RtspParseStatus::Incomplete;
    }
    const uint16_t len = static_cast<uint16_t>(
        (static_cast<uint16_t>(static_cast<uint8_t>(buf[2])) << 8) |
        static_cast<uint8_t>(buf[3]));
    if (buf.size() - 4u < len) {
        return RtspParseStatus::Incomplete;
    }
    channel = static_cast<uint8_t>(buf[1]);
    payload = buf.substr(4u, len);
    consumed = 4u + len;
    return RtspParseStatus::Complete;
}

bool AppendRtspInterleavedFrame(std::vector<uint8_t>& out,
                                uint8_t channel,
                                const uint8_t* rtp_data,
                                size_t rtp_len) {
    if (rtp_len > kMaxInterleavedRtpBytes || (rtp_len > 0 && rtp_data == nullptr)) {
        return false;
    }
    out.reserve(out.size() + 4u + rtp_len);
    out.push_back(0x24u); // '$'
    out.push_back(channel);
    out.push_back(static_cast<uint8_t>((rtp_len >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(rtp_len & 0xFFu));
    if (rtp_len > 0) {
        out.insert(out.end(), rtp_data, rtp_data + rtp_len);
    }
    return true;
}

RtspRoute RouteRtspUri(std::string_view uri) {
    RtspRoute route;
    if (uri == "*") {
        route.kind = RtspRouteKind::Wildcard;
        return route;
    }
    if (uri.empty()) {
        route.kind = RtspRouteKind::BadRequest;
        return route;
    }
    for (char c : uri) {
        if (IsAsciiCtl(c)) {
            route.kind = RtspRouteKind::BadRequest;
            return route;
        }
    }

    std::string_view path_and_query;
    if (StartsWithIgnoreCase(uri, "rtsp://")) {
        const std::string_view after_scheme = uri.substr(7);
        const size_t delim = after_scheme.find_first_of("/?\\");
        if (delim == 0) {
            route.kind = RtspRouteKind::BadRequest;
            return route;
        }
        if (delim == std::string_view::npos) {
            route.kind = RtspRouteKind::NotFound;
            return route;
        }
        if (after_scheme[delim] == '\\') {
            route.kind = RtspRouteKind::BadRequest;
            return route;
        }
        if (after_scheme[delim] == '?') {
            route.kind = RtspRouteKind::NotFound;
            return route;
        }
        path_and_query = after_scheme.substr(delim);
    } else if (uri.front() == '/') {
        path_and_query = uri;
    } else {
        route.kind = RtspRouteKind::BadRequest;
        return route;
    }

    const size_t qpos = path_and_query.find('?');
    const std::string_view path =
        (qpos == std::string_view::npos) ? path_and_query : path_and_query.substr(0, qpos);
    const std::string_view query =
        (qpos == std::string_view::npos) ? std::string_view{} : path_and_query.substr(qpos + 1);

    if (HasUnsafeUrlPath(path)) {
        route.kind = RtspRouteKind::BadRequest;
        return route;
    }
    if (!ParseTransportQueryString(query, route.transport_override)) {
        route.kind = RtspRouteKind::BadRequest;
        return route;
    }

    constexpr std::string_view kLivePrefix = "/live/";
    if (path.size() <= kLivePrefix.size() || path.substr(0, kLivePrefix.size()) != kLivePrefix) {
        route.kind = RtspRouteKind::NotFound;
        return route;
    }

    const std::string_view rest = path.substr(kLivePrefix.size());
    const size_t slash = rest.find('/');
    const std::string_view ch = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    if (!IsValidDeviceId(ch)) {
        route.kind = RtspRouteKind::BadRequest;
        return route;
    }

    if (slash != std::string_view::npos) {
        const std::string_view track = rest.substr(slash + 1);
        // Trailing slash (/live/<ch>/) is sent by RFC 2326 clients resolving Content-Base + a=control:*.
        if (!track.empty()) {
            if (track.find('/') != std::string_view::npos) {
                route.kind = RtspRouteKind::NotFound;
                return route;
            }
            route.track_id = std::string(track);
        }
    }

    route.kind = RtspRouteKind::LiveStream;
    route.channel_id.assign(ch.data(), ch.size());
    return route;
}

std::optional<RtspTransportSpec> ParseRtspTransport(std::string_view transport_header) {
    while (!transport_header.empty()) {
        const size_t comma = transport_header.find(',');
        const std::string_view proposal = (comma == std::string_view::npos)
                                              ? transport_header
                                              : transport_header.substr(0, comma);
        transport_header = (comma == std::string_view::npos)
                               ? std::string_view{}
                               : transport_header.substr(comma + 1);
        if (auto parsed = ParseSingleTransportProposal(proposal); parsed.has_value()) {
            return parsed;
        }
    }
    return std::nullopt;
}

std::string BuildRtspResponse(
    int status_code,
    std::string_view reason,
    uint32_t cseq,
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::string_view body) {
    std::string out;
    out.reserve(128 + body.size());
    out += "RTSP/1.0 " + std::to_string(status_code) + " ";
    out.append(reason.data(), reason.size());
    out += "\r\n";
    out += "CSeq: " + std::to_string(cseq) + "\r\n";

    bool has_cl = false;
    for (const auto& kv : headers) {
        if (EqualsIgnoreCase(kv.first, "Content-Length")) {
            has_cl = true;
        }
        out += kv.first + ": " + kv.second + "\r\n";
    }
    if (!body.empty() && !has_cl) {
        out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    out += "\r\n";
    if (!body.empty()) {
        out.append(body.data(), body.size());
    }
    return out;
}

} // namespace gb28181
