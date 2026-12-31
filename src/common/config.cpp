#include "common/config.h"

#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>

namespace gb28181 {
namespace {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

std::string_view StripComment(std::string_view line) {
    bool in_double = false;
    bool in_single = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"' && !in_single) {
            in_double = !in_double;
        } else if (c == '\'' && !in_double) {
            in_single = !in_single;
        } else if ((c == '#' || c == ';') && !in_double && !in_single) {
            return line.substr(0, i);
        }
    }
    return line;
}

bool ParseStringValue(std::string_view raw, std::string& out) {
    raw = Trim(raw);
    if (raw.size() >= 2 && ((raw.front() == '"' && raw.back() == '"') ||
                            (raw.front() == '\'' && raw.back() == '\''))) {
        out.assign(raw.substr(1, raw.size() - 2));
        return true;
    }
    if (!raw.empty() && (raw.front() == '"' || raw.front() == '\'')) {
        return false; // Unterminated quote
    }
    out.assign(raw);
    return true;
}

template <typename T>
bool ParseUint(std::string_view raw, T& out) {
    raw = Trim(raw);
    if (raw.empty()) {
        return false;
    }
    uint64_t val = 0;
    const auto res = std::from_chars(raw.data(), raw.data() + raw.size(), val);
    if (res.ec != std::errc{} || res.ptr != raw.data() + raw.size()) {
        return false;
    }
    if (val > static_cast<uint64_t>(std::numeric_limits<T>::max())) {
        return false;
    }
    out = static_cast<T>(val);
    return true;
}

void SetErr(std::string* err, const std::string& msg) {
    if (err != nullptr) {
        *err = msg;
    }
}

} // namespace

bool LoadConfigFromString(std::string_view content, GatewayConfig& out, std::string* err) {
    bool saw_password = false;
    size_t pos = 0;
    size_t line_no = 0;
    while (pos <= content.size()) {
        ++line_no;
        const size_t nl = content.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? content.substr(pos)
                                    : content.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? (content.size() + 1) : (nl + 1);

        line = Trim(StripComment(line));
        if (line.empty()) {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            SetErr(err, "line " + std::to_string(line_no) + ": missing '='");
            return false;
        }
        const std::string_view key = Trim(line.substr(0, eq));
        const std::string_view val = Trim(line.substr(eq + 1));

        bool ok = true;
        if (key == "sip_ip") {
            ok = ParseStringValue(val, out.sip_ip);
        } else if (key == "sip_port") {
            ok = ParseUint(val, out.sip_port);
        } else if (key == "sip_domain") {
            ok = ParseStringValue(val, out.sip_domain);
        } else if (key == "sip_id") {
            ok = ParseStringValue(val, out.sip_id);
        } else if (key == "public_ip") {
            ok = ParseStringValue(val, out.public_ip);
        } else if (key == "password") {
            ok = ParseStringValue(val, out.password);
            saw_password = ok;
        } else if (key == "keepalive_timeout_ms") {
            ok = ParseUint(val, out.keepalive_timeout_ms);
        } else if (key == "nonce_ttl_ms") {
            ok = ParseUint(val, out.nonce_ttl_ms);
        } else if (key == "catalog_refresh_ms") {
            ok = ParseUint(val, out.catalog_refresh_ms);
        } else if (key == "rtp_transport") {
            std::string raw_transport;
            ok = ParseStringValue(val, raw_transport);
            if (ok) {
                const auto parsed = ParseConfigRtpTransportMode(raw_transport);
                if (parsed.has_value()) {
                    out.rtp_transport = *parsed;
                } else {
                    ok = false;
                }
            }
        } else if (key == "rtp_port_min") {
            ok = ParseUint(val, out.rtp_port_min);
        } else if (key == "rtp_port_max") {
            ok = ParseUint(val, out.rtp_port_max);
        } else if (key == "rtp_reorder_window") {
            ok = ParseUint(val, out.rtp_reorder_window);
        } else if (key == "rtp_reorder_timeout_ms") {
            ok = ParseUint(val, out.rtp_reorder_timeout_ms);
        } else if (key == "invite_timeout_ms") {
            ok = ParseUint(val, out.invite_timeout_ms);
        } else if (key == "upstream_timeout_ms") {
            ok = ParseUint(val, out.upstream_timeout_ms);
        } else if (key == "idle_timeout_ms") {
            ok = ParseUint(val, out.idle_timeout_ms);
        } else if (key == "http_port") {
            ok = ParseUint(val, out.http_port);
        } else if (key == "rtsp_port") {
            ok = ParseUint(val, out.rtsp_port);
        } else if (key == "rtsp_udp_session_timeout_ms") {
            ok = ParseUint(val, out.rtsp_udp_session_timeout_ms);
        } else if (key == "slow_client_max_bytes") {
            ok = ParseUint(val, out.slow_client_max_bytes);
        } else {
            SetErr(err, "line " + std::to_string(line_no) + ": unknown key '" + std::string(key) + "'");
            return false;
        }

        if (!ok) {
            SetErr(err, "line " + std::to_string(line_no) + ": invalid value for '" + std::string(key) + "'");
            return false;
        }
    }

    // CONTEXT.md §4: password is required; explicit password = "" is needed to disable SIP auth.
    if (!saw_password) {
        SetErr(err, "missing required key 'password' (set password = \"\" explicitly to disable SIP auth)");
        return false;
    }
    return true;
}

bool LoadConfigFile(const std::string& path, GatewayConfig& out, std::string* err) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        SetErr(err, "failed to open config file: " + path);
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return LoadConfigFromString(oss.str(), out, err);
}

} // namespace gb28181
