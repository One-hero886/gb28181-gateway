#include "sip/sip_message.h"

#include <cctype>
#include <charconv>
#include <limits>

namespace gb28181 {
namespace {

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

std::string_view TrimOws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return s;
}

// RFC 3261 compact header normalization: v/f/t/i/l/c/m
std::string NormalizeHeaderName(std::string_view name) {
    name = TrimOws(name);
    if (name.size() == 1) {
        switch (std::tolower(static_cast<unsigned char>(name[0]))) {
            case 'v': return "via";
            case 'f': return "from";
            case 't': return "to";
            case 'i': return "call-id";
            case 'l': return "content-length";
            case 'c': return "content-type";
            case 'm': return "contact";
            default: break;
        }
    }
    std::string low(name);
    for (char& c : low) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return low;
}

template <typename T>
bool ParseStrictUint(std::string_view s, T& out) {
    s = TrimOws(s);
    if (s.empty()) {
        return false;
    }
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    uint64_t val = 0;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), val);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
        return false;
    }
    if (val > static_cast<uint64_t>(std::numeric_limits<T>::max())) {
        return false;
    }
    out = static_cast<T>(val);
    return true;
}

bool HasControlInjectionChar(std::string_view line) {
    constexpr std::string_view kForbidden("\r\n\0", 3);
    return line.find_first_of(kForbidden) != std::string_view::npos;
}

// Finds first occurrence of ch outside double-quoted strings, starting at start.
size_t FindUnquoted(std::string_view s, char ch, size_t start = 0) {
    bool in_quote = false;
    for (size_t i = start; i < s.size(); ++i) {
        if (in_quote) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                ++i;
            } else if (s[i] == '"') {
                in_quote = false;
            }
        } else {
            if (s[i] == '"') {
                in_quote = true;
            } else if (s[i] == ch) {
                return i;
            }
        }
    }
    return std::string_view::npos;
}

} // namespace

std::optional<std::string_view> SipMessage::GetHeader(std::string_view lowercase_name) const {
    for (const auto& kv : headers) {
        if (kv.first == lowercase_name) {
            return kv.second;
        }
    }
    return std::nullopt;
}

std::vector<std::string_view> SipMessage::GetHeaders(std::string_view lowercase_name) const {
    std::vector<std::string_view> result;
    for (const auto& kv : headers) {
        if (kv.first == lowercase_name) {
            result.emplace_back(kv.second);
        }
    }
    return result;
}

bool ParseSipMessage(std::string_view raw, SipMessage& out, size_t max_bytes) {
    out = SipMessage{};
    if (raw.empty() || raw.size() > max_bytes) {
        return false;
    }

    const size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string_view::npos) {
        return false;
    }

    const std::string_view header_block = raw.substr(0, sep);
    const std::string_view body_view = raw.substr(sep + 4);

    const size_t first_crlf = header_block.find("\r\n");
    if (first_crlf == std::string_view::npos) {
        return false;
    }
    const std::string_view start_line = header_block.substr(0, first_crlf);
    if (start_line.empty() || HasControlInjectionChar(start_line)) {
        return false;
    }

    if (start_line.substr(0, 8) == "SIP/2.0 ") {
        out.is_request = false;
        const std::string_view rest = start_line.substr(8);
        const size_t sp = rest.find(' ');
        const std::string_view code_sv = (sp == std::string_view::npos) ? rest : rest.substr(0, sp);
        uint32_t code = 0;
        if (code_sv.size() != 3 || !ParseStrictUint(code_sv, code) || code < 100 || code > 699) {
            return false;
        }
        out.status_code = static_cast<int>(code);
        if (sp != std::string_view::npos) {
            out.reason.assign(rest.substr(sp + 1));
        }
    } else {
        out.is_request = true;
        const size_t sp1 = start_line.find(' ');
        if (sp1 == std::string_view::npos || sp1 == 0) {
            return false;
        }
        const size_t sp2 = start_line.find(' ', sp1 + 1);
        if (sp2 == std::string_view::npos || sp2 == sp1 + 1) {
            return false;
        }
        if (start_line.substr(sp2 + 1) != "SIP/2.0") {
            return false;
        }
        out.method.assign(start_line.substr(0, sp1));
        out.request_uri.assign(start_line.substr(sp1 + 1, sp2 - sp1 - 1));
    }

    size_t pos = first_crlf + 2;
    size_t cl_count = 0;
    size_t declared_cl = 0;
    while (pos < header_block.size()) {
        const size_t next = header_block.find("\r\n", pos);
        const std::string_view line = (next == std::string_view::npos)
                                          ? header_block.substr(pos)
                                          : header_block.substr(pos, next - pos);
        pos = (next == std::string_view::npos) ? header_block.size() : (next + 2);

        if (HasControlInjectionChar(line)) {
            return false;
        }
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return false;
        }
        const std::string name = NormalizeHeaderName(line.substr(0, colon));
        const std::string_view value = TrimOws(line.substr(colon + 1));
        if (name.empty()) {
            return false;
        }
        if (name == "content-length") {
            ++cl_count;
            if (cl_count > 1 || !ParseStrictUint(value, declared_cl)) {
                return false;
            }
        }
        out.headers.emplace_back(name, std::string(value));
    }

    // Mandatory SIP headers (RFC 3261 §8.1.1): every Via must be non-empty.
    const auto vias = out.GetHeaders("via");
    if (vias.empty()) {
        return false;
    }
    for (std::string_view v : vias) {
        if (v.empty()) {
            return false;
        }
    }
    const auto from = out.GetHeader("from");
    const auto to = out.GetHeader("to");
    const auto call_id = out.GetHeader("call-id");
    const auto cseq = out.GetHeader("cseq");
    if (!from || from->empty() || !to || to->empty() ||
        !call_id || call_id->empty() || !cseq || cseq->empty()) {
        return false;
    }

    uint32_t cseq_num = 0;
    std::string cseq_method;
    if (!ParseCSeq(*cseq, cseq_num, cseq_method)) {
        return false;
    }
    if (out.is_request && cseq_method != out.method) {
        return false;
    }

    if (cl_count == 1) {
        if (declared_cl != body_view.size()) {
            return false;
        }
    } else if (!body_view.empty()) {
        return false;
    }

    out.body.assign(body_view);
    return true;
}

std::string BuildSipRequest(std::string_view method,
                            std::string_view request_uri,
                            const std::vector<std::pair<std::string, std::string>>& headers,
                            std::string_view body) {
    std::string req;
    req.reserve(512 + body.size());
    req.append(method);
    req += ' ';
    req.append(request_uri);
    req += " SIP/2.0\r\n";

    for (const auto& kv : headers) {
        req += kv.first;
        req += ": ";
        req += kv.second;
        req += "\r\n";
    }

    req += "Content-Length: ";
    req += std::to_string(body.size());
    req += "\r\n\r\n";
    req.append(body);
    return req;
}

std::string BuildSipResponse(const SipMessage& req,
                             int status_code,
                             std::string_view reason,
                             const std::vector<std::pair<std::string, std::string>>& extra_headers,
                             std::string_view body,
                             std::string_view local_to_tag) {
    std::string resp;
    resp.reserve(512 + body.size());
    resp += "SIP/2.0 ";
    resp += std::to_string(status_code);
    resp += ' ';
    resp.append(reason);
    resp += "\r\n";

    for (std::string_view via : req.GetHeaders("via")) {
        resp += "Via: ";
        resp.append(via);
        resp += "\r\n";
    }

    if (auto from = req.GetHeader("from")) {
        resp += "From: ";
        resp.append(*from);
        resp += "\r\n";
    }
    if (auto to = req.GetHeader("to")) {
        resp += "To: ";
        resp.append(*to);
        if (!local_to_tag.empty() && !ExtractHeaderParam(*to, "tag").has_value()) {
            resp += ";tag=";
            resp.append(local_to_tag);
        }
        resp += "\r\n";
    }
    if (auto call_id = req.GetHeader("call-id")) {
        resp += "Call-ID: ";
        resp.append(*call_id);
        resp += "\r\n";
    }
    if (auto cseq = req.GetHeader("cseq")) {
        resp += "CSeq: ";
        resp.append(*cseq);
        resp += "\r\n";
    }

    for (const auto& kv : extra_headers) {
        resp += kv.first;
        resp += ": ";
        resp += kv.second;
        resp += "\r\n";
    }

    resp += "Content-Length: ";
    resp += std::to_string(body.size());
    resp += "\r\n\r\n";
    resp.append(body);
    return resp;
}

std::optional<std::string> ExtractHeaderParam(std::string_view header_val, std::string_view param_name) {
    if (param_name.empty()) {
        return std::nullopt;
    }

    // If an unquoted <...> URI is present (e.g. From/To/Contact), search header params after '>'.
    size_t search_from = 0;
    const size_t lt = FindUnquoted(header_val, '<');
    if (lt != std::string_view::npos) {
        const size_t gt = header_val.find('>', lt + 1);
        if (gt != std::string_view::npos) {
            search_from = gt + 1;
        }
    }

    size_t pos = FindUnquoted(header_val, ';', search_from);
    while (pos != std::string_view::npos) {
        size_t start = pos + 1;
        while (start < header_val.size() && (header_val[start] == ' ' || header_val[start] == '\t')) {
            ++start;
        }
        const size_t end = FindUnquoted(header_val, ';', start);
        const std::string_view item = (end == std::string_view::npos)
                                          ? header_val.substr(start)
                                          : header_val.substr(start, end - start);
        const size_t eq = item.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view key = TrimOws(item.substr(0, eq));
            if (AsciiIEqual(key, param_name)) {
                std::string_view val = TrimOws(item.substr(eq + 1));
                if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
                    val = val.substr(1, val.size() - 2);
                } else {
                    const size_t stop = val.find_first_of(" \t,>");
                    if (stop != std::string_view::npos) {
                        val = val.substr(0, stop);
                    }
                }
                return std::string(val);
            }
        }
        pos = end;
    }
    return std::nullopt;
}

std::optional<std::string> ExtractUriUser(std::string_view header_or_uri) {
    // Prefer URI enclosed in unquoted <...> so display names like "SIP:Lobby" cannot mislead.
    std::string_view target = header_or_uri;
    const size_t lt = FindUnquoted(header_or_uri, '<');
    if (lt != std::string_view::npos) {
        const size_t gt = header_or_uri.find('>', lt + 1);
        if (gt == std::string_view::npos) {
            return std::nullopt;
        }
        target = header_or_uri.substr(lt + 1, gt - lt - 1);
    }

    size_t user_start = std::string_view::npos;
    for (size_t i = 0; i + 4 <= target.size(); ++i) {
        if (AsciiIEqual(target.substr(i, 4), "sip:")) {
            user_start = i + 4;
            break;
        }
        if (i + 5 <= target.size() && AsciiIEqual(target.substr(i, 5), "sips:")) {
            user_start = i + 5;
            break;
        }
    }
    if (user_start == std::string_view::npos) {
        return std::nullopt;
    }

    const size_t at = target.find('@', user_start);
    if (at == std::string_view::npos || at == user_start) {
        return std::nullopt;
    }
    const std::string_view user = target.substr(user_start, at - user_start);
    if (user.find_first_of(" \t;<>\"") != std::string_view::npos) {
        return std::nullopt;
    }
    return std::string(user);
}

bool IsValidDeviceId(std::string_view device_id) {
    if (device_id.size() != 20) {
        return false;
    }
    for (char c : device_id) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

bool ParseCSeq(std::string_view cseq_val, uint32_t& seq_out, std::string& method_out) {
    cseq_val = TrimOws(cseq_val);
    const size_t sp = cseq_val.find_first_of(" \t");
    if (sp == std::string_view::npos) {
        return false;
    }
    if (!ParseStrictUint(cseq_val.substr(0, sp), seq_out)) {
        return false;
    }
    const std::string_view method = TrimOws(cseq_val.substr(sp + 1));
    if (method.empty() || method.find_first_of(" \t") != std::string_view::npos) {
        return false;
    }
    method_out.assign(method);
    return true;
}

// RFC 3261 §10.2.1.1 & §10.3: Contact ;expires= takes precedence over Expires header.
bool ParseExpires(const SipMessage& msg, uint32_t default_sec, uint32_t& expires_out) {
    if (auto contact = msg.GetHeader("contact")) {
        if (auto param = ExtractHeaderParam(*contact, "expires")) {
            return ParseStrictUint(*param, expires_out);
        }
    }
    if (auto exp = msg.GetHeader("expires")) {
        return ParseStrictUint(*exp, expires_out);
    }
    expires_out = default_sec;
    return true;
}

std::optional<std::string> ExtractXmlTag(std::string_view xml, std::string_view tag_name) {
    if (tag_name.empty()) {
        return std::nullopt;
    }
    const std::string open_tag = "<" + std::string(tag_name) + ">";
    const std::string close_tag = "</" + std::string(tag_name) + ">";
    const size_t start = xml.find(open_tag);
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    const size_t val_start = start + open_tag.size();
    const size_t end = xml.find(close_tag, val_start);
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view val = xml.substr(val_start, end - val_start);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t' || val.front() == '\r' || val.front() == '\n')) {
        val.remove_prefix(1);
    }
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t' || val.back() == '\r' || val.back() == '\n')) {
        val.remove_suffix(1);
    }
    return std::string(val);
}

} // namespace gb28181
