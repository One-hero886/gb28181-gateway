#include "common/config.h"
#include "http_flv/http_codec.h"
#include "rtp/rfc4571_framer.h"
#include "rtp/rtp_packet.h"
#include "sip/sdp.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using gb28181::BuildGbInviteSdp;
using gb28181::BuildRfc4571Frame;
using gb28181::GatewayConfig;
using gb28181::GbSdpInfo;
using gb28181::HttpParseStatus;
using gb28181::HttpRequest;
using gb28181::HttpRouteKind;
using gb28181::LoadConfigFromString;
using gb28181::ParseGbSdp;
using gb28181::ParseHttpRequest;
using gb28181::ParseRtpPacket;
using gb28181::Rfc4571Framer;
using gb28181::Rfc4571Status;
using gb28181::RouteHttpRequest;
using gb28181::RtpPacketView;
using gb28181::RtpTransportMode;

namespace {

std::vector<uint8_t> MakeRtpPacket(uint16_t seq, uint32_t ts, uint32_t ssrc,
                                   const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> pkt(12 + payload.size());
    pkt[0] = 0x80u;
    pkt[1] = 0x60u; // PT=96
    pkt[2] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
    pkt[3] = static_cast<uint8_t>(seq & 0xFFu);
    pkt[4] = static_cast<uint8_t>((ts >> 24) & 0xFFu);
    pkt[5] = static_cast<uint8_t>((ts >> 16) & 0xFFu);
    pkt[6] = static_cast<uint8_t>((ts >> 8) & 0xFFu);
    pkt[7] = static_cast<uint8_t>(ts & 0xFFu);
    pkt[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFFu);
    pkt[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFFu);
    pkt[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFFu);
    pkt[11] = static_cast<uint8_t>(ssrc & 0xFFu);
    for (size_t i = 0; i < payload.size(); ++i) {
        pkt[12 + i] = payload[i];
    }
    return pkt;
}

void TestRfc4571FramerHalfAndCoalesced() {
    const auto rtp1 = MakeRtpPacket(100, 3600, 0x05F5E101u, {0x00, 0x00, 0x01, 0xBA, 0x44});
    const auto rtp2 = MakeRtpPacket(101, 7200, 0x05F5E101u, {0xDE, 0xAD, 0xBE, 0xEF, 0x55, 0x66});
    const auto rtp3 = MakeRtpPacket(102, 10800, 0x05F5E101u, {0x01, 0x02});

    const auto f1 = BuildRfc4571Frame(rtp1.data(), rtp1.size());
    const auto f2 = BuildRfc4571Frame(rtp2.data(), rtp2.size());
    const auto f3 = BuildRfc4571Frame(rtp3.data(), rtp3.size());

    // Exact 2-byte big-endian length header verification (17 = 0x0011)
    assert(f1.size() == 2 + rtp1.size());
    assert(f1[0] == 0x00 && f1[1] == 0x11);

    // 0. Independent fixed wire-level RFC 4571 hex fixture (not self-round-tripped):
    //    Frame A: 12-byte boundary (0-byte payload RTP header, len=0x000C, seq=1, ssrc=0x05F5E101)
    //    Frame B: 17-byte RFC 4571 RTP packet (len=0x0011, seq=2, payload=00 00 01 BA 44)
    {
        const uint8_t wire_hex[] = {
            // Frame A: len = 12 (0x000C)
            0x00, 0x0C,
            0x80, 0x60, 0x00, 0x01, 0x00, 0x00, 0x0E, 0x10, 0x05, 0xF5, 0xE1, 0x01,
            // Frame B: len = 17 (0x0011)
            0x00, 0x11,
            0x80, 0x60, 0x00, 0x02, 0x00, 0x00, 0x1C, 0x20, 0x05, 0xF5, 0xE1, 0x01,
            0x00, 0x00, 0x01, 0xBA, 0x44
        };
        Rfc4571Framer framer;
        std::vector<std::vector<uint8_t>> out;
        auto cb = [&](const uint8_t* p, size_t n) { out.emplace_back(p, p + n); };
        assert(framer.Feed(wire_hex, sizeof(wire_hex), cb) == Rfc4571Status::NeedMoreData);
        assert(out.size() == 2);
        assert(out[0].size() == 12);
        assert(out[1].size() == 17);
        RtpPacketView v0{};
        RtpPacketView v1{};
        assert(ParseRtpPacket(out[0].data(), out[0].size(), v0) && v0.seq == 1 && v0.payload_len == 0);
        assert(ParseRtpPacket(out[1].data(), out[1].size(), v1) && v1.seq == 2 && v1.payload_len == 5 &&
               v1.payload[0] == 0x00 && v1.payload[3] == 0xBA && v1.payload[4] == 0x44);
    }

    // 1. Feed byte-by-byte (splits 2-byte length header across 1B boundaries)
    {
        std::vector<uint8_t> stream;
        stream.insert(stream.end(), f1.begin(), f1.end());
        stream.insert(stream.end(), f2.begin(), f2.end());

        Rfc4571Framer framer;
        std::vector<std::vector<uint8_t>> out;
        auto cb = [&](const uint8_t* p, size_t n) { out.emplace_back(p, p + n); };

        for (uint8_t b : stream) {
            const auto st = framer.Feed(&b, 1, cb);
            assert(st == Rfc4571Status::Ok || st == Rfc4571Status::NeedMoreData);
        }
        assert(out.size() == 2);
        assert(out[0] == rtp1);
        assert(out[1] == rtp2);
        assert(framer.buffered_bytes() == 0);

        RtpPacketView v{};
        assert(ParseRtpPacket(out[0].data(), out[0].size(), v));
        assert(v.seq == 100 && v.ssrc == 0x05F5E101u && v.payload_len == 5);
    }

    // 2. Coalesced 3-frame buffer with max_frames=2 budget, then Drain remaining frame
    {
        std::vector<uint8_t> coalesced;
        coalesced.insert(coalesced.end(), f1.begin(), f1.end());
        coalesced.insert(coalesced.end(), f2.begin(), f2.end());
        coalesced.insert(coalesced.end(), f3.begin(), f3.end());

        Rfc4571Framer framer;
        std::vector<std::vector<uint8_t>> out;
        auto cb = [&](const uint8_t* p, size_t n) { out.emplace_back(p, p + n); };

        assert(framer.Feed(coalesced.data(), coalesced.size(), cb, /*max_frames=*/2) == Rfc4571Status::Ok);
        assert(out.size() == 2);
        assert(framer.has_complete_frame());

        assert(framer.Drain(cb, /*max_frames=*/2) == Rfc4571Status::NeedMoreData);
        assert(out.size() == 3);
        assert(out[2] == rtp3);
        assert(framer.buffered_bytes() == 0);
    }

    // 3. Malformed frame lengths (0 and 11 < 12) must fail fast without OOB
    {
        Rfc4571Framer framer;
        const uint8_t zero_len[2] = {0x00, 0x00};
        assert(framer.Feed(zero_len, 2, [](const uint8_t*, size_t) {}) == Rfc4571Status::FrameTooShort);

        framer.Reset();
        const uint8_t short_len[13] = {0x00, 0x0B, 0x80, 0x60, 0, 1, 0, 0, 0, 0, 1, 2, 3};
        assert(framer.Feed(short_len, sizeof(short_len), [](const uint8_t*, size_t) {}) ==
               Rfc4571Status::FrameTooShort);
    }

    // 4. Buffer overflow protection (both 2-byte declared-length in Drain() and Feed() cap)
    {
        Rfc4571Framer framer(/*max_buffer_bytes=*/64);
        // Feed ONLY 2 bytes declaring 256B > 64B -> hits Drain() declared-length check immediately.
        const uint8_t declared_big[2] = {0x01, 0x00};
        assert(framer.Feed(declared_big, sizeof(declared_big), [](const uint8_t*, size_t) {}) ==
               Rfc4571Status::BufferOverflow);

        framer.Reset();
        std::vector<uint8_t> big(80, 0xAA);
        assert(framer.Feed(big.data(), big.size(), [](const uint8_t*, size_t) {}) ==
               Rfc4571Status::BufferOverflow);
    }

    // 5. Boundary max RFC 4571 frame length = 65535 (0xFFFF)
    {
        const auto max_rtp = MakeRtpPacket(555, 90000, 0x05F5E101u, std::vector<uint8_t>(65535 - 12, 0x5A));
        assert(max_rtp.size() == 65535);
        const auto max_frame = BuildRfc4571Frame(max_rtp.data(), max_rtp.size());
        assert(max_frame.size() == 65537 && max_frame[0] == 0xFF && max_frame[1] == 0xFF);
        Rfc4571Framer framer;
        size_t got_len = 0;
        assert(framer.Feed(max_frame.data(), max_frame.size(),
                           [&](const uint8_t*, size_t n) { got_len = n; }) == Rfc4571Status::NeedMoreData);
        assert(got_len == 65535);
    }

    // 6. Budget boundary followed immediately by illegal length (< 12) must report has_pending_drain()==true
    {
        std::vector<uint8_t> burst = f1;
        burst.push_back(0x00);
        burst.push_back(0x05); // illegal < 12 right after 1st frame
        Rfc4571Framer framer;
        size_t count = 0;
        auto cb = [&](const uint8_t*, size_t) { ++count; };
        assert(framer.Feed(burst.data(), burst.size(), cb, /*max_frames=*/1) == Rfc4571Status::Ok);
        assert(count == 1);
        assert(framer.has_pending_drain());
        assert(framer.Drain(cb, /*max_frames=*/1) == Rfc4571Status::FrameTooShort);
    }
}

void TestTcpPassiveSdp() {
    const std::string sdp = BuildGbInviteSdp(
        "34020000002000000001", "34020000001320000001", "123.57.71.72", 10002, 100000001u,
        RtpTransportMode::TcpPassive);

    assert(sdp.find("m=video 10002 TCP/RTP/AVP 96\r\n") != std::string::npos);
    assert(sdp.find("a=setup:passive\r\n") != std::string::npos);
    assert(sdp.find("a=connection:new\r\n") != std::string::npos);
    assert(sdp.find("y=0100000001\r\n") != std::string::npos);

    GbSdpInfo info;
    assert(ParseGbSdp(sdp, info));
    assert(info.ip == "123.57.71.72");
    assert(info.port == 10002);
    assert(info.payload_type == 96);
    assert(info.transport == RtpTransportMode::TcpPassive);
    assert(info.setup == "passive");
    assert(info.connection == "new");
    assert(info.has_ssrc && info.ssrc == 100000001u);

    // Independent fixed RFC 4145 device 200 OK SDP fixture (a=setup:active, a=sendonly, port 9)
    const std::string device_200_sdp =
        "v=0\r\n"
        "o=34020000001320000001 0 0 IN IP4 192.168.1.50\r\n"
        "s=Play\r\n"
        "c=IN IP4 192.168.1.50\r\n"
        "t=0 0\r\n"
        "m=video 9 TCP/RTP/AVP 96\r\n"
        "a=sendonly\r\n"
        "a=rtpmap:96 PS/90000\r\n"
        "a=setup:active\r\n"
        "a=connection:new\r\n"
        "y=0200000099\r\n";
    GbSdpInfo dev_info;
    assert(ParseGbSdp(device_200_sdp, dev_info));
    assert(dev_info.transport == RtpTransportMode::TcpPassive);
    assert(dev_info.port == 9);
    assert(dev_info.setup == "active");
    assert(dev_info.direction == "sendonly");
    assert(dev_info.has_ssrc && dev_info.ssrc == 200000099u);

    // Non-compliant TCP-active camera sending port 0 still parses SSRC; unknown proto RTP/SAVP rejected.
    const std::string port0_tcp =
        "v=0\r\nc=IN IP4 10.0.0.5\r\nm=video 0 TCP/RTP/AVP 96\r\na=setup:active\r\ny=0200000077\r\n";
    GbSdpInfo port0_info;
    assert(ParseGbSdp(port0_tcp, port0_info));
    assert(port0_info.transport == RtpTransportMode::TcpPassive && port0_info.ssrc == 200000077u);

    const std::string unknown_proto =
        "v=0\r\nc=IN IP4 10.0.0.5\r\nm=video 10000 RTP/SAVP 96\r\n";
    GbSdpInfo bad_proto_info;
    assert(!ParseGbSdp(unknown_proto, bad_proto_info));

    // Default UDP SDP remains 100% v1 compatible
    const std::string udp_sdp = BuildGbInviteSdp(
        "34020000002000000001", "34020000001320000001", "127.0.0.1", 10000, 100000001u);
    assert(udp_sdp.find("m=video 10000 RTP/AVP 96\r\n") != std::string::npos);
    assert(udp_sdp.find("a=setup:") == std::string::npos);
    GbSdpInfo udp_info;
    assert(ParseGbSdp(udp_sdp, udp_info));
    assert(udp_info.transport == RtpTransportMode::Udp);
}

void TestConfigAndHttpRouteTransport() {
    {
        GatewayConfig cfg;
        std::string err;
        assert(LoadConfigFromString("password = \"\"\nrtp_transport = \"tcp_passive\"\n", cfg, &err));
        assert(cfg.rtp_transport == RtpTransportMode::TcpPassive);

        GatewayConfig cfg_default;
        assert(LoadConfigFromString("password = \"\"\n", cfg_default, &err));
        assert(cfg_default.rtp_transport == RtpTransportMode::Udp);

        // Strict fail-closed config: "tcp" and "quic" rejected (must be "udp" or "tcp_passive").
        GatewayConfig cfg_bad;
        assert(!LoadConfigFromString("password = \"\"\nrtp_transport = \"tcp\"\n", cfg_bad, &err));
        assert(!LoadConfigFromString("password = \"\"\nrtp_transport = \"quic\"\n", cfg_bad, &err));
        assert(!err.empty());
    }

    auto parse_and_route = [](const std::string& raw) {
        HttpRequest req;
        size_t consumed = 0;
        assert(ParseHttpRequest(raw, req, consumed) == HttpParseStatus::Complete);
        return RouteHttpRequest(req);
    };

    const auto r_tcp = parse_and_route(
        "GET /live/34020000001320000001.flv?transport=tcp HTTP/1.1\r\nHost: x\r\n\r\n");
    assert(r_tcp.kind == HttpRouteKind::LiveFlv);
    assert(r_tcp.device_id == "34020000001320000001");
    assert(r_tcp.transport_override.has_value() && *r_tcp.transport_override == RtpTransportMode::TcpPassive);

    const auto r_udp = parse_and_route(
        "GET /live/34020000001320000001.flv?foo=1&transport=udp HTTP/1.1\r\nHost: x\r\n\r\n");
    assert(r_udp.kind == HttpRouteKind::LiveFlv);
    assert(r_udp.transport_override.has_value() && *r_udp.transport_override == RtpTransportMode::Udp);

    const auto r_none = parse_and_route(
        "GET /live/34020000001320000001.flv HTTP/1.1\r\nHost: x\r\n\r\n");
    assert(r_none.kind == HttpRouteKind::LiveFlv);
    assert(!r_none.transport_override.has_value());

    // Strict query validation: only "tcp" | "udp" accepted.
    const auto r_bad = parse_and_route(
        "GET /live/34020000001320000001.flv?transport=bogus HTTP/1.1\r\nHost: x\r\n\r\n");
    assert(r_bad.kind == HttpRouteKind::BadRequest);
    const auto r_bad_alias = parse_and_route(
        "GET /live/34020000001320000001.flv?transport=tcp_passive HTTP/1.1\r\nHost: x\r\n\r\n");
    assert(r_bad_alias.kind == HttpRouteKind::BadRequest);
}

} // namespace

int main() {
    TestRfc4571FramerHalfAndCoalesced();
    TestTcpPassiveSdp();
    TestConfigAndHttpRouteTransport();
    std::cout << "test_rfc4571_sdp PASSED\n";
    return 0;
}
