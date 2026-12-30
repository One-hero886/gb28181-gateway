#pragma once

#include <string>
#include <string_view>

namespace gb28181 {

struct DigestAuthParams {
    std::string username;
    std::string realm;
    std::string nonce;
    std::string uri;
    std::string response;
    std::string algorithm;
    std::string qop;
    std::string nc;
    std::string cnonce;
};

struct DigestChallengeParams {
    std::string realm;
    std::string nonce;
    std::string algorithm;
    std::string qop;
};

bool ParseAuthorizationHeader(std::string_view header, DigestAuthParams& out);
bool ParseWwwAuthenticateHeader(std::string_view header, DigestChallengeParams& out);

// RFC 2617 Digest MD5: supports both no-qop and qop=auth (with nc + cnonce).
std::string ComputeDigestResponse(std::string_view username,
                                  std::string_view realm,
                                  std::string_view password,
                                  std::string_view method,
                                  std::string_view uri,
                                  std::string_view nonce,
                                  std::string_view qop = "",
                                  std::string_view nc = "",
                                  std::string_view cnonce = "");

// Verifies RFC 2617 Digest auth using auth.username (not forced equal to DeviceID).
// When expected_uri is non-empty, requires auth.uri == expected_uri (RFC 2617 §3.2.2.5).
bool VerifyDigestAuth(const DigestAuthParams& auth,
                      std::string_view expected_realm,
                      std::string_view expected_nonce,
                      std::string_view password,
                      std::string_view method,
                      std::string_view expected_uri = "");

std::string BuildWwwAuthenticateHeader(std::string_view realm, std::string_view nonce);

// Cryptographically random 32-char lowercase hex nonce; returns "" if OS entropy fails.
std::string GenerateRandomNonce();

} // namespace gb28181
