#include "common/config.h"
#include "common/md5.h"
#include "sip/sip_auth.h"
#include "sip/sip_message.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                   \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n";    \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

#define EXPECT_EQ(actual, expected)                                                         \
    do {                                                                                    \
        auto _a = (actual);                                                                 \
        auto _e = (expected);                                                               \
        if (!(_a == _e)) {                                                                  \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #actual           \
                      << " != " #expected << " (got='" << _a << "', expected='" << _e       \
                      << "')\n";                                                            \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

// Spec A1: RFC 1321 MD5 standard vectors + multi-block padding boundary
void TestMd5VectorsA1() {
    EXPECT_EQ(gb28181::Md5Hex(""), std::string("d41d8cd98f00b204e9800998ecf8427e"));
    EXPECT_EQ(gb28181::Md5Hex("abc"), std::string("900150983cd24fb0d6963f7d28e17f72"));
    EXPECT_EQ(gb28181::Md5Hex("message digest"), std::string("f96b697d7cb7938d525a2f31aaf161d0"));
    EXPECT_EQ(gb28181::Md5Hex("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"),
              std::string("d174ab98d277d9f5a5611c2c9f419d9f"));
    // 56 bytes forces padding across into a second 64-byte block
    EXPECT_EQ(gb28181::Md5Hex(std::string(56, 'a')), std::string("3b0c8ac703f828b04c6c197006d17218"));
}

// Minimal .toml/.ini config loading
void TestConfigLoader() {
    const std::string cfg_text =
        "# Gateway config\n"
        "[sip]\n"
        "sip_ip = \"0.0.0.0\"\n"
        "sip_port = 5060\n"
        "sip_domain = \"3402000000\"\n"
        "sip_id = \"34020000002000000001\"\n"
        "public_ip = \"123.57.71.72\"\n"
        "password = \"12345678\" # inline comment\n"
        "keepalive_timeout_ms = 45000\n"
        "nonce_ttl_ms = 15000\n"
        "\n"
        "[rtp]\n"
        "rtp_port_min = 10000\n"
        "rtp_port_max = 20000\n"
        "[http]\n"
        "http_port = 8088\n";

    gb28181::GatewayConfig cfg;
    std::string err;
    EXPECT_TRUE(gb28181::LoadConfigFromString(cfg_text, cfg, &err));
    EXPECT_EQ(cfg.sip_port, static_cast<uint16_t>(5060));
    EXPECT_EQ(cfg.sip_domain, std::string("3402000000"));
    EXPECT_EQ(cfg.sip_id, std::string("34020000002000000001"));
    EXPECT_EQ(cfg.public_ip, std::string("123.57.71.72"));
    EXPECT_EQ(cfg.password, std::string("12345678"));
    EXPECT_EQ(cfg.keepalive_timeout_ms, static_cast<uint64_t>(45000));
    EXPECT_EQ(cfg.nonce_ttl_ms, static_cast<uint64_t>(15000));
    EXPECT_EQ(cfg.http_port, static_cast<uint16_t>(8088));

    // Empty password explicitly set is allowed (skip auth mode)
    gb28181::GatewayConfig empty_pw_cfg;
    EXPECT_TRUE(gb28181::LoadConfigFromString("password = \"\"\n", empty_pw_cfg, &err));
    EXPECT_EQ(empty_pw_cfg.password, std::string(""));

    // Omitting password entirely must fail closed (CONTEXT.md §4)
    gb28181::GatewayConfig missing_pw_cfg;
    EXPECT_TRUE(!gb28181::LoadConfigFromString("sip_port = 5060\n", missing_pw_cfg, &err));

    // Invalid numeric value rejected
    gb28181::GatewayConfig bad_cfg;
    EXPECT_TRUE(!gb28181::LoadConfigFromString("password = \"123\"\nsip_port = 99999\n", bad_cfg, &err));

    // Real temporary file load test (including ';' INI comments and missing file failure)
    char tmp_path[] = "/tmp/gb28181_cfg_XXXXXX";
    const int tmp_fd = ::mkstemp(tmp_path);
    EXPECT_TRUE(tmp_fd >= 0);
    if (tmp_fd >= 0) {
        ::close(tmp_fd);
        {
            std::ofstream ofs(tmp_path);
            ofs << "; INI semicolon comment\n"
                << "[sip]\n"
                << "sip_port = 5061 ; inline semicolon comment\n"
                << "public_ip = \"10.20.30.40\"\n"
                << "password = \"file_pw_#;1\"\n";
        }
        gb28181::GatewayConfig file_cfg;
        EXPECT_TRUE(gb28181::LoadConfigFile(tmp_path, file_cfg, &err));
        EXPECT_EQ(file_cfg.sip_port, static_cast<uint16_t>(5061));
        EXPECT_EQ(file_cfg.public_ip, std::string("10.20.30.40"));
        EXPECT_EQ(file_cfg.password, std::string("file_pw_#;1"));
        ::unlink(tmp_path);
    }
    gb28181::GatewayConfig nonexistent_cfg;
    EXPECT_TRUE(!gb28181::LoadConfigFile("/tmp/gb28181_no_such_file_999999.toml", nonexistent_cfg, &err));
}

// Spec A2: RFC 2617 Digest MD5 (no-qop + qop=auth + username != DeviceID + tamper rejection)
void TestDigestAuthA2() {
    // 1. Spec A2 vector (no qop)
    const std::string expected_no_qop = "945d27bc2d7d3494c2ced3104ee2fc6e";
    EXPECT_EQ(gb28181::ComputeDigestResponse("34020000001320000001",
                                             "3402000000",
                                             "12345678",
                                             "REGISTER",
                                             "sip:34020000002000000001@3402000000",
                                             "a1b2c3d4e5f6"),
              expected_no_qop);

    const std::string auth_hdr_no_qop =
        "Digest username=\"34020000001320000001\", realm=\"3402000000\", "
        "nonce=\"a1b2c3d4e5f6\", uri=\"sip:34020000002000000001@3402000000\", "
        "response=\"945d27bc2d7d3494c2ced3104ee2fc6e\", algorithm=MD5";
    gb28181::DigestAuthParams parsed_no_qop;
    EXPECT_TRUE(gb28181::ParseAuthorizationHeader(auth_hdr_no_qop, parsed_no_qop));
    EXPECT_TRUE(gb28181::VerifyDigestAuth(parsed_no_qop, "3402000000", "a1b2c3d4e5f6", "12345678", "REGISTER"));
    // Single-character password tamper must fail
    EXPECT_TRUE(!gb28181::VerifyDigestAuth(parsed_no_qop, "3402000000", "a1b2c3d4e5f6", "12345679", "REGISTER"));
    // Nonce mismatch must fail
    EXPECT_TRUE(!gb28181::VerifyDigestAuth(parsed_no_qop, "3402000000", "a1b2c3d4e5f7", "12345678", "REGISTER"));

    // 2. RFC 2617 Section 3.5 official qop=auth worked example
    EXPECT_EQ(gb28181::ComputeDigestResponse("Mufasa",
                                             "testrealm@host.com",
                                             "Circle Of Life",
                                             "GET",
                                             "/dir/index.html",
                                             "dcd98b7102dd2f0e8b11d0f600bfb0c093",
                                             "auth",
                                             "00000001",
                                             "0a4f113b"),
              std::string("6629fae49393a05397450978507c4ef1"));

    // 3. Spec A2 with qop=auth
    const std::string auth_hdr_qop =
        "Digest username=\"34020000001320000001\", realm=\"3402000000\", "
        "nonce=\"a1b2c3d4e5f6\", uri=\"sip:34020000002000000001@3402000000\", "
        "qop=auth, nc=00000001, cnonce=\"0a4f113b\", "
        "response=\"3ded963ea4e68ef035a0e61f6a970208\", algorithm=MD5";
    gb28181::DigestAuthParams parsed_qop;
    EXPECT_TRUE(gb28181::ParseAuthorizationHeader(auth_hdr_qop, parsed_qop));
    EXPECT_EQ(parsed_qop.qop, std::string("auth"));
    EXPECT_EQ(parsed_qop.nc, std::string("00000001"));
    EXPECT_EQ(parsed_qop.cnonce, std::string("0a4f113b"));
    EXPECT_TRUE(gb28181::VerifyDigestAuth(parsed_qop, "3402000000", "a1b2c3d4e5f6", "12345678", "REGISTER"));
    EXPECT_TRUE(!gb28181::VerifyDigestAuth(parsed_qop, "3402000000", "a1b2c3d4e5f6", "12345670", "REGISTER"));

    // 4. username != DeviceID must still verify cleanly when password matches
    const std::string auth_hdr_other_user =
        "Digest username=\"cam_admin\", realm=\"3402000000\", "
        "nonce=\"a1b2c3d4e5f6\", uri=\"sip:34020000002000000001@3402000000\", "
        "qop=auth, nc=00000001, cnonce=\"deadbeef\", "
        "response=\"4086931ffe106c1a5fc023f5305d734b\"";
    gb28181::DigestAuthParams parsed_other;
    EXPECT_TRUE(gb28181::ParseAuthorizationHeader(auth_hdr_other_user, parsed_other));
    EXPECT_EQ(parsed_other.username, std::string("cam_admin"));
    EXPECT_TRUE(gb28181::VerifyDigestAuth(parsed_other, "3402000000", "a1b2c3d4e5f6", "12345678", "REGISTER"));

    // 5. Digest edge cases: uppercase hex accepted; bad algorithm/qop/uri/unclosed-quote rejected
    gb28181::DigestAuthParams upper_resp = parsed_no_qop;
    upper_resp.response = "945D27BC2D7D3494C2CED3104EE2FC6E";
    EXPECT_TRUE(gb28181::VerifyDigestAuth(
        upper_resp, "3402000000", "a1b2c3d4e5f6", "12345678", "REGISTER",
        "sip:34020000002000000001@3402000000"));
    EXPECT_TRUE(!gb28181::VerifyDigestAuth(
        upper_resp, "3402000000", "a1b2c3d4e5f6", "12345678", "REGISTER",
        "sip:wrong_uri@3402000000"));
    gb28181::DigestAuthParams bad_alg = parsed_no_qop;
    bad_alg.algorithm = "SHA-256";
    EXPECT_TRUE(!gb28181::VerifyDigestAuth(bad_alg, "3402000000", "a1b2c3d4e5f6", "12345678", "REGISTER"));
    gb28181::DigestAuthParams bad_qop = parsed_qop;
    bad_qop.qop = "auth-int";
    EXPECT_TRUE(!gb28181::VerifyDigestAuth(bad_qop, "3402000000", "a1b2c3d4e5f6", "12345678", "REGISTER"));
    gb28181::DigestAuthParams unclosed;
    EXPECT_TRUE(!gb28181::ParseAuthorizationHeader(
        "Digest username=\"unclosed, realm=\"3402000000\"", unclosed));

    // 6. Random nonce generation: 32 hex chars and distinct across calls
    const std::string n1 = gb28181::GenerateRandomNonce();
    const std::string n2 = gb28181::GenerateRandomNonce();
    EXPECT_EQ(n1.size(), static_cast<size_t>(32));
    EXPECT_EQ(n2.size(), static_cast<size_t>(32));
    EXPECT_TRUE(n1 != n2);
}

// Spec A3: SIP REGISTER with multi-Via & compact headers + Keepalive XML + Response preservation + DeviceID validation
void TestSipMessageAndXmlA3() {
    // 1. Multi-Via + compact headers (v/f/t/i/m/l) REGISTER
    const std::string raw_reg =
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 10.0.0.2:5060;rport;branch=z9hG4bK-proxy-1\r\n"
        "v: SIP/2.0/UDP 192.168.1.50:5060;branch=z9hG4bK-cam-2\r\n"
        "f: <sip:34020000001320000001@3402000000>;tag=fromtag123\r\n"
        "t: <sip:34020000001320000001@3402000000>\r\n"
        "i: call-id-reg-001@192.168.1.50\r\n"
        "CSeq: 1 REGISTER\r\n"
        "m: <sip:34020000001320000001@192.168.1.50:5060>\r\n"
        "Expires: 3600\r\n"
        "l: 0\r\n"
        "\r\n";

    gb28181::SipMessage reg;
    EXPECT_TRUE(gb28181::ParseSipMessage(raw_reg, reg));
    EXPECT_TRUE(reg.is_request);
    EXPECT_EQ(reg.method, std::string("REGISTER"));
    EXPECT_EQ(reg.request_uri, std::string("sip:34020000002000000001@3402000000"));

    // Both Via headers preserved in exact order
    const auto vias = reg.GetHeaders("via");
    EXPECT_EQ(vias.size(), static_cast<size_t>(2));
    if (vias.size() == 2) {
        EXPECT_EQ(std::string(vias[0]), std::string("SIP/2.0/UDP 10.0.0.2:5060;rport;branch=z9hG4bK-proxy-1"));
        EXPECT_EQ(std::string(vias[1]), std::string("SIP/2.0/UDP 192.168.1.50:5060;branch=z9hG4bK-cam-2"));
        auto br0 = gb28181::ExtractHeaderParam(vias[0], "branch");
        EXPECT_TRUE(br0.has_value());
        if (br0) EXPECT_EQ(*br0, std::string("z9hG4bK-proxy-1"));
    }

    auto call_id = reg.GetHeader("call-id");
    EXPECT_TRUE(call_id.has_value());
    if (call_id) EXPECT_EQ(std::string(*call_id), std::string("call-id-reg-001@192.168.1.50"));

    auto from = reg.GetHeader("from");
    EXPECT_TRUE(from.has_value());
    if (from) {
        auto from_tag = gb28181::ExtractHeaderParam(*from, "tag");
        EXPECT_TRUE(from_tag.has_value());
        if (from_tag) EXPECT_EQ(*from_tag, std::string("fromtag123"));
        auto dev_id = gb28181::ExtractUriUser(*from);
        EXPECT_TRUE(dev_id.has_value());
        if (dev_id) {
            EXPECT_EQ(*dev_id, std::string("34020000001320000001"));
            EXPECT_TRUE(gb28181::IsValidDeviceId(*dev_id));
        }
    }

    uint32_t cseq_num = 0;
    std::string cseq_method;
    auto cseq = reg.GetHeader("cseq");
    EXPECT_TRUE(cseq.has_value() && gb28181::ParseCSeq(*cseq, cseq_num, cseq_method));
    EXPECT_EQ(cseq_num, static_cast<uint32_t>(1));
    EXPECT_EQ(cseq_method, std::string("REGISTER"));

    uint32_t expires = 0;
    EXPECT_TRUE(gb28181::ParseExpires(reg, 3600, expires));
    EXPECT_EQ(expires, static_cast<uint32_t>(3600));

    // BuildSipResponse must echo ALL Via headers in order + From/To(+tag)/Call-ID/CSeq
    const std::string resp_raw = gb28181::BuildSipResponse(
        reg, 200, "OK", {{"Expires", "3600"}}, "", "srvtag99");
    gb28181::SipMessage resp;
    EXPECT_TRUE(gb28181::ParseSipMessage(resp_raw, resp));
    EXPECT_TRUE(!resp.is_request);
    EXPECT_EQ(resp.status_code, 200);
    const auto resp_vias = resp.GetHeaders("via");
    EXPECT_EQ(resp_vias.size(), static_cast<size_t>(2));
    if (resp_vias.size() == 2) {
        EXPECT_EQ(std::string(resp_vias[0]), std::string(vias[0]));
        EXPECT_EQ(std::string(resp_vias[1]), std::string(vias[1]));
    }
    auto resp_to = resp.GetHeader("to");
    EXPECT_TRUE(resp_to.has_value());
    if (resp_to) {
        auto to_tag = gb28181::ExtractHeaderParam(*resp_to, "tag");
        EXPECT_TRUE(to_tag.has_value());
        if (to_tag) EXPECT_EQ(*to_tag, std::string("srvtag99"));
    }
    auto resp_call_id = resp.GetHeader("call-id");
    EXPECT_TRUE(resp_call_id.has_value() && *resp_call_id == "call-id-reg-001@192.168.1.50");
    auto resp_cseq = resp.GetHeader("cseq");
    EXPECT_TRUE(resp_cseq.has_value() && *resp_cseq == "1 REGISTER");

    // 2. Keepalive MESSAGE XML with compact Content-Type (c:) and Content-Length (l:)
    const std::string xml_body =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Notify>\r\n"
        "<CmdType>Keepalive</CmdType>\r\n"
        "<SN>42</SN>\r\n"
        "<DeviceID>34020000001320000001</DeviceID>\r\n"
        "<Status>OK</Status>\r\n"
        "</Notify>\r\n";
    const std::string raw_msg =
        "MESSAGE sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 192.168.1.50:5060;branch=z9hG4bK-ka-1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=ka-from\r\n"
        "To: <sip:34020000002000000001@3402000000>\r\n"
        "Call-ID: ka-call-1\r\n"
        "CSeq: 20 MESSAGE\r\n"
        "c: Application/MANSCDP+xml\r\n"
        "l: " + std::to_string(xml_body.size()) + "\r\n"
        "\r\n" + xml_body;

    gb28181::SipMessage ka;
    EXPECT_TRUE(gb28181::ParseSipMessage(raw_msg, ka));
    auto ct = ka.GetHeader("content-type");
    EXPECT_TRUE(ct.has_value() && *ct == "Application/MANSCDP+xml");
    auto cmd = gb28181::ExtractXmlTag(ka.body, "CmdType");
    auto dev = gb28181::ExtractXmlTag(ka.body, "DeviceID");
    EXPECT_TRUE(cmd.has_value() && *cmd == "Keepalive");
    EXPECT_TRUE(dev.has_value() && *dev == "34020000001320000001");

    // 3. DeviceID 20-digit numeric validation
    EXPECT_TRUE(gb28181::IsValidDeviceId("34020000001320000001"));
    EXPECT_TRUE(!gb28181::IsValidDeviceId("3402000000132000000"));   // 19 digits
    EXPECT_TRUE(!gb28181::IsValidDeviceId("340200000013200000012")); // 21 digits
    EXPECT_TRUE(!gb28181::IsValidDeviceId("3402000000132000000A"));  // non-digit
    EXPECT_TRUE(!gb28181::IsValidDeviceId(""));

    // 4. Quoted display names & quoted header params + Contact ;expires= precedence + existing To tag preserved
    auto quoted_user = gb28181::ExtractUriUser(
        "\"SIP:Lobby->1\" <sip:34020000001320000001@3402000000>;tag=abc");
    EXPECT_TRUE(quoted_user.has_value() && *quoted_user == "34020000001320000001");
    auto quoted_tag = gb28181::ExtractHeaderParam(
        "\"Cam->1\" <sip:34020000001320000001@3402000000>;+sip.instance=\"<urn:a;tag=fake>\";tag=real9",
        "tag");
    EXPECT_TRUE(quoted_tag.has_value() && *quoted_tag == "real9");

    // Contact ;expires=0 takes precedence over Expires: 3600 (RFC 3261 §10.2.1.1 / §10.3)
    const std::string raw_contact_exp =
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 10.0.0.1:5060;branch=z9hG4bK-ce\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=f1\r\n"
        "To: <sip:34020000001320000001@3402000000>;tag=existing_to\r\n"
        "Call-ID: ce-1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Contact: <sip:34020000001320000001@10.0.0.1:5060>;+sip.instance=\"<urn:x;expires=999>\";expires=0\r\n"
        "Expires: 3600\r\n"
        "Content-Length: 0\r\n\r\n";
    gb28181::SipMessage ce_msg;
    EXPECT_TRUE(gb28181::ParseSipMessage(raw_contact_exp, ce_msg));
    uint32_t ce_exp = 99;
    EXPECT_TRUE(gb28181::ParseExpires(ce_msg, 3600, ce_exp));
    EXPECT_EQ(ce_exp, static_cast<uint32_t>(0));

    // BuildSipResponse must NOT duplicate existing To ;tag=
    const std::string resp_existing_tag = gb28181::BuildSipResponse(ce_msg, 200, "OK", {}, "", "new_tag");
    EXPECT_TRUE(resp_existing_tag.find("tag=existing_to") != std::string::npos);
    EXPECT_TRUE(resp_existing_tag.find("new_tag") == std::string::npos);
}

// Edge Case 4: Malformed SIP packets (missing mandatory headers, Content-Length mismatch, oversized)
void TestMalformedSipEdgeCase4() {
    gb28181::SipMessage msg;

    // Missing Via
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: 0\r\n\r\n", msg));

    // Missing From
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: 0\r\n\r\n", msg));

    // Missing To
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: 0\r\n\r\n", msg));

    // Missing Call-ID
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: 0\r\n\r\n", msg));

    // Missing CSeq
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "Content-Length: 0\r\n\r\n", msg));

    // Content-Length larger than actual body
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "MESSAGE sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000002000000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 MESSAGE\r\n"
        "Content-Length: 100\r\n\r\nshort", msg));

    // Content-Length smaller than actual body
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "MESSAGE sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000002000000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 MESSAGE\r\n"
        "Content-Length: 2\r\n\r\nlonger_body", msg));

    // Non-numeric Content-Length
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: abc\r\n\r\n", msg));

    // Duplicate Content-Length
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: 0\r\n"
        "l: 0\r\n\r\n", msg));

    // Oversized datagram (> 65535 bytes)
    std::string huge_body(gb28181::kMaxSipMessageBytes + 100, 'X');
    const std::string oversized =
        "MESSAGE sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000002000000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 MESSAGE\r\n"
        "Content-Length: " + std::to_string(huge_body.size()) + "\r\n\r\n" + huge_body;
    EXPECT_TRUE(!gb28181::ParseSipMessage(oversized, msg));

    // CSeq method mismatch with request line
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 INVITE\r\n"
        "Content-Length: 0\r\n\r\n", msg));

    // Bare \n header injection must be rejected
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\nX-Injected: evil\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: 0\r\n\r\n", msg));

    // Embedded NUL byte in header line must be rejected
    std::string nul_msg =
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: 0\r\n\r\n";
    nul_msg[nul_msg.find("c1") + 1] = '\0';
    EXPECT_TRUE(!gb28181::ParseSipMessage(nul_msg, msg));

    // Empty second Via header must be rejected
    EXPECT_TRUE(!gb28181::ParseSipMessage(
        "REGISTER sip:34020000002000000001@3402000000 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 1.2.3.4:5060;branch=z9hG4bK1\r\n"
        "Via: \r\n"
        "From: <sip:34020000001320000001@3402000000>;tag=1\r\n"
        "To: <sip:34020000001320000001@3402000000>\r\n"
        "Call-ID: c1\r\n"
        "CSeq: 1 REGISTER\r\n"
        "Content-Length: 0\r\n\r\n", msg));
}

} // namespace

int main() {
    TestMd5VectorsA1();
    TestConfigLoader();
    TestDigestAuthA2();
    TestSipMessageAndXmlA3();
    TestMalformedSipEdgeCase4();

    if (g_failures == 0) {
        std::cout << "[PASS] test_common_sip_codec\n";
        return 0;
    }
    std::cerr << "[FAIL] test_common_sip_codec: " << g_failures << " failures\n";
    return 1;
}
