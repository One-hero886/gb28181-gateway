#include "http_flv/http_codec.h"

#include "sip/sip_message.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace gb28181 {

namespace {

bool IsUpperAlpha(char c) {
    return c >= 'A' && c <= 'Z';
}

bool IsCtl(char c) {
    const auto u = static_cast<unsigned char>(c);
    return u < 0x20u || u == 0x7Fu;
}

bool IsHeaderNameChar(char c) {
    const auto u = static_cast<unsigned char>(c);
    return u > 0x20u && u < 0x7Fu && c != ':';
}

char ToLowerAscii(char c) {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

bool ContainsPercentHex(std::string_view s, char hi, char lo) {
    for (size_t i = 0; i + 2 < s.size(); ++i) {
        if (s[i] == '%' &&
            ToLowerAscii(s[i + 1]) == hi &&
            ToLowerAscii(s[i + 2]) == lo) {
            return true;
        }
    }
    return false;
}

bool HasUnsafePath(std::string_view path) {
    if (path.empty() || path.front() != '/') {
        return true;
    }
    for (char c : path) {
        if (c == '\\' || IsCtl(c)) {
            return true;
        }
    }
    if (path.find("..") != std::string_view::npos) {
        return true;
    }
    if (ContainsPercentHex(path, '2', 'e') ||
        ContainsPercentHex(path, '2', 'f') ||
        ContainsPercentHex(path, '5', 'c') ||
        ContainsPercentHex(path, '0', '0')) {
        return true;
    }
    return false;
}

// Validates one UTF-8 sequence starting at s[i]; returns its byte length (1..4) or 0 if invalid.
size_t ValidUtf8SeqLen(std::string_view s, size_t i) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80u) {
        return 1;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (i + 1 < s.size() && (static_cast<unsigned char>(s[i + 1]) & 0xC0u) == 0x80u) {
            return 2;
        }
        return 0;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (i + 2 < s.size()) {
            const auto b1 = static_cast<unsigned char>(s[i + 1]);
            const auto b2 = static_cast<unsigned char>(s[i + 2]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                if (b0 == 0xE0u && b1 < 0xA0u) return 0; // overlong
                if (b0 == 0xEDu && b1 >= 0xA0u) return 0; // UTF-16 surrogate
                return 3;
            }
        }
        return 0;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (i + 3 < s.size()) {
            const auto b1 = static_cast<unsigned char>(s[i + 1]);
            const auto b2 = static_cast<unsigned char>(s[i + 2]);
            const auto b3 = static_cast<unsigned char>(s[i + 3]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                if (b0 == 0xF0u && b1 < 0x90u) return 0; // overlong
                if (b0 == 0xF4u && b1 > 0x8Fu) return 0; // > U+10FFFF
                return 4;
            }
        }
        return 0;
    }
    return 0;
}

void AppendJsonEscaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        const auto u = static_cast<unsigned char>(c);
        switch (c) {
            case '"':  out += "\\\""; ++i; break;
            case '\\': out += "\\\\"; ++i; break;
            case '\b': out += "\\b";  ++i; break;
            case '\f': out += "\\f";  ++i; break;
            case '\n': out += "\\n";  ++i; break;
            case '\r': out += "\\r";  ++i; break;
            case '\t': out += "\\t";  ++i; break;
            default:
                if (u < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(u));
                    out += buf;
                    ++i;
                } else if (u == 0x7Fu) {
                    out += "\\ufffd";
                    ++i;
                } else if (u < 0x80u) {
                    out.push_back(c);
                    ++i;
                } else {
                    const size_t seq = ValidUtf8SeqLen(s, i);
                    if (seq > 0) {
                        out.append(s.data() + i, seq);
                        i += seq;
                    } else {
                        // Replace raw non-UTF-8 bytes (e.g. GB2312/GBK) with U+FFFD for RFC 8259 JSON validity.
                        out += "\\ufffd";
                        ++i;
                    }
                }
                break;
        }
    }
    out.push_back('"');
}

bool ParseTransportQueryParam(std::string_view target,
                              std::optional<RtpTransportMode>& out) {
    out.reset();
    const size_t qpos = target.find('?');
    if (qpos == std::string_view::npos) {
        return true;
    }
    std::string_view query = target.substr(qpos + 1);
    while (!query.empty()) {
        const size_t amp = query.find('&');
        const std::string_view pair =
            (amp == std::string_view::npos) ? query : query.substr(0, amp);
        query = (amp == std::string_view::npos) ? std::string_view{} : query.substr(amp + 1);
        if (pair.empty()) {
            continue;
        }
        const size_t eq = pair.find('=');
        const std::string_view key = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
        if (key == "transport") {
            if (eq == std::string_view::npos) {
                return false;
            }
            const auto mode = ParseQueryRtpTransportMode(pair.substr(eq + 1));
            if (!mode.has_value()) {
                return false;
            }
            out = *mode;
        }
    }
    return true;
}

} // namespace

HttpParseStatus ParseHttpRequest(std::string_view buf,
                                 HttpRequest& out,
                                 size_t& consumed,
                                 size_t max_header_bytes) {
    consumed = 0;
    const size_t end_pos = buf.find("\r\n\r\n");
    if (end_pos == std::string_view::npos) {
        if (buf.size() > max_header_bytes) {
            return HttpParseStatus::TooLarge;
        }
        if (buf.find('\0') != std::string_view::npos) {
            return HttpParseStatus::Invalid;
        }
        return HttpParseStatus::Incomplete;
    }

    const size_t total_len = end_pos + 4u;
    if (total_len > max_header_bytes) {
        return HttpParseStatus::TooLarge;
    }

    const std::string_view header_block = buf.substr(0, end_pos);
    if (header_block.find('\0') != std::string_view::npos) {
        return HttpParseStatus::Invalid;
    }

    const size_t line_end = header_block.find("\r\n");
    const std::string_view req_line =
        (line_end == std::string_view::npos) ? header_block : header_block.substr(0, line_end);

    const size_t sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) {
        return HttpParseStatus::Invalid;
    }
    const size_t sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || sp2 == sp1 + 1 ||
        req_line.find(' ', sp2 + 1) != std::string_view::npos) {
        return HttpParseStatus::Invalid;
    }

    const std::string_view method = req_line.substr(0, sp1);
    const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string_view version = req_line.substr(sp2 + 1);

    for (char c : method) {
        if (!IsUpperAlpha(c)) {
            return HttpParseStatus::Invalid;
        }
    }
    if (target.empty() || target.front() != '/') {
        return HttpParseStatus::Invalid;
    }
    for (char c : target) {
        if (IsCtl(c)) {
            return HttpParseStatus::Invalid;
        }
    }
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        return HttpParseStatus::Invalid;
    }

    // Validate header lines.
    if (line_end != std::string_view::npos) {
        size_t pos = line_end + 2u;
        while (pos < header_block.size()) {
            const size_t next = header_block.find("\r\n", pos);
            const std::string_view line = (next == std::string_view::npos)
                                              ? header_block.substr(pos)
                                              : header_block.substr(pos, next - pos);
            const size_t colon = line.find(':');
            if (colon == std::string_view::npos || colon == 0) {
                return HttpParseStatus::Invalid;
            }
            for (size_t i = 0; i < colon; ++i) {
                if (!IsHeaderNameChar(line[i])) {
                    return HttpParseStatus::Invalid;
                }
            }
            if (line.find('\r') != std::string_view::npos ||
                line.find('\n') != std::string_view::npos) {
                return HttpParseStatus::Invalid;
            }
            if (next == std::string_view::npos) {
                break;
            }
            pos = next + 2u;
        }
    }

    const size_t qpos = target.find('?');
    const std::string_view path = (qpos == std::string_view::npos) ? target : target.substr(0, qpos);

    out.method.assign(method);
    out.target.assign(target);
    out.path.assign(path);
    out.version.assign(version);
    consumed = total_len;
    return HttpParseStatus::Complete;
}

HttpRoute RouteHttpRequest(const HttpRequest& req) {
    if (HasUnsafePath(req.path)) {
        return HttpRoute{HttpRouteKind::BadRequest, "", std::nullopt};
    }

    if (req.method == "OPTIONS") {
        return HttpRoute{HttpRouteKind::OptionsPreflight, "", std::nullopt};
    }
    if (req.method != "GET") {
        return HttpRoute{HttpRouteKind::MethodNotAllowed, "", std::nullopt};
    }

    if (req.path == "/" || req.path == "/index.html") {
        return HttpRoute{HttpRouteKind::IndexHtml, "", std::nullopt};
    }
    if (req.path == "/api/streams") {
        return HttpRoute{HttpRouteKind::ApiStreams, "", std::nullopt};
    }

    constexpr std::string_view kLivePrefix = "/live/";
    constexpr std::string_view kFlvSuffix = ".flv";
    if (req.path.size() >= kLivePrefix.size() &&
        std::string_view(req.path).substr(0, kLivePrefix.size()) == kLivePrefix) {
        const std::string_view rest = std::string_view(req.path).substr(kLivePrefix.size());
        if (rest.size() <= kFlvSuffix.size() ||
            rest.substr(rest.size() - kFlvSuffix.size()) != kFlvSuffix) {
            return HttpRoute{HttpRouteKind::BadRequest, "", std::nullopt};
        }
        const std::string_view dev_id = rest.substr(0, rest.size() - kFlvSuffix.size());
        if (!IsValidDeviceId(dev_id)) {
            return HttpRoute{HttpRouteKind::BadRequest, "", std::nullopt};
        }
        std::optional<RtpTransportMode> transport_override;
        if (!ParseTransportQueryParam(req.target, transport_override)) {
            return HttpRoute{HttpRouteKind::BadRequest, "", std::nullopt};
        }
        return HttpRoute{HttpRouteKind::LiveFlv, std::string(dev_id), transport_override};
    }

    return HttpRoute{HttpRouteKind::NotFound, "", std::nullopt};
}

std::string BuildFlvStreamResponseHeaders(bool chunked) {
    std::string out = "HTTP/1.1 200 OK\r\n"
                      "Content-Type: video/x-flv\r\n";
    if (chunked) {
        out += "Transfer-Encoding: chunked\r\n";
    }
    out += "Cache-Control: no-cache\r\n"
           "Access-Control-Allow-Origin: *\r\n"
           "Connection: close\r\n"
           "\r\n";
    return out;
}

std::string BuildCorsPreflightResponse() {
    // RFC 9110 §8.6: a server MUST NOT send Content-Length in a 204 No Content response.
    return BuildHttpResponse(
        204, "No Content", "", "",
        {{"Access-Control-Allow-Methods", "GET, OPTIONS"},
         {"Access-Control-Allow-Headers", "*"}});
}

std::string BuildHttpResponse(
    int status_code,
    std::string_view reason,
    std::string_view content_type,
    std::string_view body,
    const std::vector<std::pair<std::string, std::string>>& extra_headers) {
    std::string out;
    out.reserve(256 + body.size());
    out += "HTTP/1.1 ";
    out += std::to_string(status_code);
    out.push_back(' ');
    out.append(reason.data(), reason.size());
    out += "\r\n";
    if (!content_type.empty()) {
        out += "Content-Type: ";
        out.append(content_type.data(), content_type.size());
        out += "\r\n";
    }
    if (status_code != 204) {
        out += "Content-Length: ";
        out += std::to_string(body.size());
        out += "\r\n";
    }
    out += "Cache-Control: no-cache\r\n";
    out += "Access-Control-Allow-Origin: *\r\n";
    for (const auto& kv : extra_headers) {
        out += kv.first;
        out += ": ";
        out += kv.second;
        out += "\r\n";
    }
    out += "Connection: close\r\n\r\n";
    if (status_code != 204) {
        out.append(body.data(), body.size());
    }
    return out;
}

std::string BuildStreamsJson(const std::vector<DeviceSession>& devices,
                             const std::vector<StreamStatsSnapshot>& streams) {
    std::vector<DeviceSession> sorted_devices = devices;
    std::sort(sorted_devices.begin(), sorted_devices.end(),
              [](const DeviceSession& a, const DeviceSession& b) {
                  return a.device_id < b.device_id;
              });
    std::vector<StreamStatsSnapshot> sorted_streams = streams;
    std::sort(sorted_streams.begin(), sorted_streams.end(),
              [](const StreamStatsSnapshot& a, const StreamStatsSnapshot& b) {
                  const std::string& ka = a.channel_id.empty() ? a.device_id : a.channel_id;
                  const std::string& kb = b.channel_id.empty() ? b.device_id : b.channel_id;
                  return ka < kb;
              });

    std::string out;
    out.reserve(128 + sorted_devices.size() * 128 + sorted_streams.size() * 192);
    out += "{\"devices\":[";
    for (size_t i = 0; i < sorted_devices.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        const auto& d = sorted_devices[i];
        out += "{\"device_id\":";
        AppendJsonEscaped(out, d.device_id);
        out += ",\"peer\":";
        AppendJsonEscaped(out, d.peer_ip + ":" + std::to_string(d.peer_port));
        out += ",\"last_seen_ms\":";
        out += std::to_string(d.last_seen_ms);
        out += ",\"channels\":[";
        for (size_t j = 0; j < d.channels.size(); ++j) {
            if (j > 0) {
                out.push_back(',');
            }
            const auto& ch = d.channels[j];
            out += "{\"channel_id\":";
            AppendJsonEscaped(out, ch.channel_id);
            out += ",\"name\":";
            AppendJsonEscaped(out, ch.name);
            out += ",\"status\":";
            AppendJsonEscaped(out, ch.status.empty() ? "ON" : ch.status);
            out.push_back('}');
        }
        out += "]}";
    }
    out += "],\"streams\":[";
    for (size_t i = 0; i < sorted_streams.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        const auto& s = sorted_streams[i];
        const std::string& ch_id = s.channel_id.empty() ? s.device_id : s.channel_id;
        out += "{\"device_id\":";
        AppendJsonEscaped(out, s.device_id);
        out += ",\"channel_id\":";
        AppendJsonEscaped(out, ch_id);
        out += ",\"state\":";
        AppendJsonEscaped(out, s.state);
        out += ",\"transport\":";
        AppendJsonEscaped(out, s.transport.empty() ? "udp" : s.transport);
        out += ",\"rtp_port\":";
        out += std::to_string(s.rtp_port);
        out += ",\"ssrc\":";
        out += std::to_string(s.ssrc);
        out += ",\"sinks\":";
        out += std::to_string(s.sinks);
        out += ",\"rtp_received\":";
        out += std::to_string(s.rtp_received);
        out += ",\"rtp_reordered\":";
        out += std::to_string(s.rtp_reordered);
        out += ",\"rtp_lost\":";
        out += std::to_string(s.rtp_lost);
        out += ",\"frames\":";
        out += std::to_string(s.frames);
        out.push_back('}');
    }
    out += "]}";
    return out;
}

} // namespace gb28181
