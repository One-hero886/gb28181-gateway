#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gb28181 {

inline constexpr size_t kMaxSipMessageBytes = 65535;
inline constexpr uint32_t kMaxRegisterExpiresSec = 3600;

struct SipMessage {
    bool is_request{true};
    std::string method;       // REGISTER / MESSAGE / INVITE / ACK / BYE
    std::string request_uri;
    int status_code{0};       // 100 / 200 / 400 / 401 / 403 / 404 ...
    std::string reason;
    // Lowercase canonical header name (compact forms v/f/t/i/l/c/m normalized), insertion order preserved.
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::optional<std::string_view> GetHeader(std::string_view lowercase_name) const;
    std::vector<std::string_view> GetHeaders(std::string_view lowercase_name) const;
};

// Strict parser: rejects oversized datagrams, missing mandatory headers
// (via/from/to/call-id/cseq), CSeq method mismatch, and Content-Length mismatch.
bool ParseSipMessage(std::string_view raw, SipMessage& out, size_t max_bytes = kMaxSipMessageBytes);

// Builds a SIP request with the given headers and exact Content-Length.
std::string BuildSipRequest(std::string_view method,
                            std::string_view request_uri,
                            const std::vector<std::pair<std::string, std::string>>& headers,
                            std::string_view body = "");

// Builds a SIP response preserving ALL Via headers in original order, plus From, To (adding tag if absent),
// Call-ID, CSeq, optional extra_headers, and exact Content-Length.
std::string BuildSipResponse(const SipMessage& req,
                             int status_code,
                             std::string_view reason,
                             const std::vector<std::pair<std::string, std::string>>& extra_headers = {},
                             std::string_view body = "",
                             std::string_view local_to_tag = "");

// Extracts ";param=value" (case-insensitive param name, strips optional quotes).
std::optional<std::string> ExtractHeaderParam(std::string_view header_val, std::string_view param_name);

// Extracts user part from "sip:<user>@..." or "<sip:<user>@...>".
std::optional<std::string> ExtractUriUser(std::string_view header_or_uri);

// GB/T 28181 DeviceID validation: strictly 20 ASCII digits.
bool IsValidDeviceId(std::string_view device_id);

// Parses "1 REGISTER" -> seq=1, method="REGISTER".
bool ParseCSeq(std::string_view cseq_val, uint32_t& seq_out, std::string& method_out);

// Parses Expires header (or Contact ;expires=...) returning default_sec if absent; returns false if malformed.
bool ParseExpires(const SipMessage& msg, uint32_t default_sec, uint32_t& expires_out);

// Minimal XML leaf tag extractor (<Tag>value</Tag>).
std::optional<std::string> ExtractXmlTag(std::string_view xml, std::string_view tag_name);

} // namespace gb28181
