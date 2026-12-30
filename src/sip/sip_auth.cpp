#include "sip/sip_auth.h"

#include "common/md5.h"

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <fstream>
#include <sys/random.h>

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

bool ConstantTimeEqualLowerHex(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a[i])));
        const unsigned char cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b[i])));
        diff |= static_cast<unsigned char>(ca ^ cb);
    }
    return diff == 0;
}

bool ParseDigestHeaderCommon(std::string_view header, DigestAuthParams& out) {
    out = DigestAuthParams{};
    size_t i = 0;
    while (i < header.size() && (header[i] == ' ' || header[i] == '\t')) {
        ++i;
    }
    if (header.size() - i < 7) {
        return false;
    }
    if (!AsciiIEqual(header.substr(i, 6), "digest") ||
        (header[i + 6] != ' ' && header[i + 6] != '\t')) {
        return false;
    }
    i += 7;

    while (i < header.size()) {
        while (i < header.size() && (header[i] == ' ' || header[i] == '\t' || header[i] == ',')) {
            ++i;
        }
        if (i >= header.size()) {
            break;
        }
        const size_t key_start = i;
        while (i < header.size() && header[i] != '=' && header[i] != ',') {
            ++i;
        }
        if (i >= header.size() || header[i] != '=') {
            return false;
        }
        std::string_view key = header.substr(key_start, i - key_start);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) {
            key.remove_suffix(1);
        }
        ++i; // skip '='
        while (i < header.size() && (header[i] == ' ' || header[i] == '\t')) {
            ++i;
        }
        if (i >= header.size()) {
            return false;
        }

        std::string val;
        if (header[i] == '"') {
            ++i;
            bool closed = false;
            while (i < header.size()) {
                if (header[i] == '\\' && i + 1 < header.size()) {
                    val.push_back(header[i + 1]);
                    i += 2;
                    continue;
                }
                if (header[i] == '"') {
                    ++i;
                    closed = true;
                    break;
                }
                val.push_back(header[i++]);
            }
            if (!closed) {
                return false;
            }
        } else {
            const size_t val_start = i;
            while (i < header.size() && header[i] != ',' && header[i] != ' ' && header[i] != '\t') {
                ++i;
            }
            val.assign(header.substr(val_start, i - val_start));
        }

        if (AsciiIEqual(key, "username")) {
            out.username = std::move(val);
        } else if (AsciiIEqual(key, "realm")) {
            out.realm = std::move(val);
        } else if (AsciiIEqual(key, "nonce")) {
            out.nonce = std::move(val);
        } else if (AsciiIEqual(key, "uri")) {
            out.uri = std::move(val);
        } else if (AsciiIEqual(key, "response")) {
            out.response = std::move(val);
        } else if (AsciiIEqual(key, "algorithm")) {
            out.algorithm = std::move(val);
        } else if (AsciiIEqual(key, "qop")) {
            out.qop = std::move(val);
        } else if (AsciiIEqual(key, "nc")) {
            out.nc = std::move(val);
        } else if (AsciiIEqual(key, "cnonce")) {
            out.cnonce = std::move(val);
        }
    }
    return true;
}

} // namespace

bool ParseAuthorizationHeader(std::string_view header, DigestAuthParams& out) {
    if (!ParseDigestHeaderCommon(header, out)) {
        return false;
    }
    return !out.username.empty() && !out.realm.empty() && !out.nonce.empty() &&
           !out.uri.empty() && !out.response.empty();
}

bool ParseWwwAuthenticateHeader(std::string_view header, DigestChallengeParams& out) {
    out = DigestChallengeParams{};
    DigestAuthParams parsed;
    if (!ParseDigestHeaderCommon(header, parsed)) {
        return false;
    }
    out.realm = std::move(parsed.realm);
    out.nonce = std::move(parsed.nonce);
    out.algorithm = std::move(parsed.algorithm);
    out.qop = std::move(parsed.qop);
    return !out.realm.empty() && !out.nonce.empty();
}

std::string ComputeDigestResponse(std::string_view username,
                                  std::string_view realm,
                                  std::string_view password,
                                  std::string_view method,
                                  std::string_view uri,
                                  std::string_view nonce,
                                  std::string_view qop,
                                  std::string_view nc,
                                  std::string_view cnonce) {
    std::string a1;
    a1.reserve(username.size() + realm.size() + password.size() + 2);
    a1.append(username);
    a1.push_back(':');
    a1.append(realm);
    a1.push_back(':');
    a1.append(password);
    const std::string ha1 = Md5Hex(a1);

    std::string a2;
    a2.reserve(method.size() + uri.size() + 1);
    a2.append(method);
    a2.push_back(':');
    a2.append(uri);
    const std::string ha2 = Md5Hex(a2);

    if (qop.empty()) {
        std::string buf;
        buf.reserve(ha1.size() + nonce.size() + ha2.size() + 2);
        buf.append(ha1);
        buf.push_back(':');
        buf.append(nonce);
        buf.push_back(':');
        buf.append(ha2);
        return Md5Hex(buf);
    }

    if (!AsciiIEqual(qop, "auth") || nc.empty() || cnonce.empty()) {
        return "";
    }

    std::string buf;
    buf.reserve(ha1.size() + nonce.size() + nc.size() + cnonce.size() + 4 + ha2.size() + 5);
    buf.append(ha1);
    buf.push_back(':');
    buf.append(nonce);
    buf.push_back(':');
    buf.append(nc);
    buf.push_back(':');
    buf.append(cnonce);
    buf.append(":auth:");
    buf.append(ha2);
    return Md5Hex(buf);
}

bool VerifyDigestAuth(const DigestAuthParams& auth,
                      std::string_view expected_realm,
                      std::string_view expected_nonce,
                      std::string_view password,
                      std::string_view method,
                      std::string_view expected_uri) {
    if (auth.username.empty() || auth.uri.empty() || auth.response.size() != 32) {
        return false;
    }
    if (auth.realm != expected_realm || auth.nonce != expected_nonce) {
        return false;
    }
    if (!expected_uri.empty() && auth.uri != expected_uri) {
        return false;
    }
    if (!auth.algorithm.empty() && !AsciiIEqual(auth.algorithm, "md5")) {
        return false;
    }
    const std::string expected = ComputeDigestResponse(
        auth.username, expected_realm, password, method, auth.uri, expected_nonce,
        auth.qop, auth.nc, auth.cnonce);
    if (expected.size() != 32) {
        return false;
    }
    return ConstantTimeEqualLowerHex(auth.response, expected);
}

std::string BuildWwwAuthenticateHeader(std::string_view realm, std::string_view nonce) {
    std::string hdr = "Digest realm=\"";
    hdr.append(realm);
    hdr += "\", nonce=\"";
    hdr.append(nonce);
    hdr += "\", algorithm=MD5";
    return hdr;
}

std::string GenerateRandomNonce() {
    uint8_t bytes[16] = {};
    size_t got = 0;
    while (got < sizeof(bytes)) {
        const ssize_t n = ::getrandom(bytes + got, sizeof(bytes) - got, GRND_NONBLOCK);
        if (n > 0) {
            got += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (got < sizeof(bytes)) {
        std::ifstream urandom("/dev/urandom", std::ios::binary);
        if (urandom.is_open()) {
            urandom.read(reinterpret_cast<char*>(bytes + got),
                         static_cast<std::streamsize>(sizeof(bytes) - got));
            got += static_cast<size_t>(urandom.gcount());
        }
    }
    if (got < sizeof(bytes)) {
        return ""; // Fail closed: never emit a predictable zero nonce.
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(32, '0');
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        out[i * 2] = kHex[bytes[i] >> 4U];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0FU];
    }
    return out;
}

} // namespace gb28181
