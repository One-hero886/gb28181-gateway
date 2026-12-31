#include "common/config.h"
#include "sip/catalog.h"
#include "sip/device_manager.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using gb28181::BuildCatalogQueryXml;
using gb28181::CatalogAssembler;
using gb28181::CatalogResponsePacket;
using gb28181::ChannelInfo;
using gb28181::DeviceManager;
using gb28181::DeviceManagerConfig;
using gb28181::GatewayConfig;
using gb28181::kMaxChannelsPerDevice;
using gb28181::LoadConfigFromString;
using gb28181::ParseCatalogResponseXml;

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                            \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond);             \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

#define EXPECT_EQ(a, b)                                                              \
    do {                                                                             \
        const auto lhs_ = (a);                                                       \
        const auto rhs_ = (b);                                                       \
        if (lhs_ != rhs_) {                                                          \
            std::fprintf(stderr, "FAIL line %d: %s != %s\n", __LINE__, #a, #b);      \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

constexpr const char* kNvr1 = "34020000001110000001";
constexpr const char* kNvr2 = "34020000001110000002";
constexpr const char* kIpcV1 = "34020000001320000099";
constexpr const char* kCh1 = "34020000001310000001";
constexpr const char* kCh2 = "34020000001310000002";
constexpr const char* kCh3 = "34020000001310000003";

// 1. Fixed XML fixture: BuildCatalogQueryXml + multi-packet ParseCatalogResponseXml (SumNum=3: Num=2 + Num=1)
//    with ON/OFF status normalization and invalid non-20-digit channel ID ignored.
void TestCatalogXmlAndMultiPacketAssembly() {
    const std::string query = BuildCatalogQueryXml(kNvr1, 42);
    EXPECT_TRUE(query.find("<Query>") != std::string::npos);
    EXPECT_TRUE(query.find("<CmdType>Catalog</CmdType>") != std::string::npos);
    EXPECT_TRUE(query.find("<SN>42</SN>") != std::string::npos);
    EXPECT_TRUE(query.find(std::string("<DeviceID>") + kNvr1 + "</DeviceID>") != std::string::npos);

    // Fixed SPEC-v2 E2 XML fragment 1: SumNum=4 (3 valid + 1 invalid), frag1 carries 2 valid + 1 invalid.
    const std::string frag1_xml =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Response>\r\n"
        "<CmdType>Catalog</CmdType>\r\n"
        "<SN>77</SN>\r\n"
        "<DeviceID>34020000001110000001</DeviceID>\r\n"
        "<SumNum>4</SumNum>\r\n"
        "<DeviceList Num=\"3\">\r\n"
        "<Item>\r\n"
        "  <DeviceID>34020000001310000001</DeviceID>\r\n"
        "  <Name>Gate Cam 1</Name>\r\n"
        "  <Status>ON</Status>\r\n"
        "</Item>\r\n"
        "<Item>\r\n"
        "  <DeviceID>bad-id-123</DeviceID>\r\n"
        "  <Name>Invalid Cam</Name>\r\n"
        "  <Status>ON</Status>\r\n"
        "</Item>\r\n"
        "<Item>\r\n"
        "  <DeviceID>34020000001310000002</DeviceID>\r\n"
        "  <Name>Lobby Cam 2</Name>\r\n"
        "  <Status>off</Status>\r\n"
        "</Item>\r\n"
        "</DeviceList>\r\n"
        "</Response>\r\n";

    // Fixed XML fragment 2: remaining 1 valid item (missing <Status> defaults to "ON").
    const std::string frag2_xml =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Response>\r\n"
        "<CmdType>Catalog</CmdType>\r\n"
        "<SN>77</SN>\r\n"
        "<DeviceID>34020000001110000001</DeviceID>\r\n"
        "<SumNum>4</SumNum>\r\n"
        "<DeviceList Num=\"1\">\r\n"
        "<Item>\r\n"
        "  <DeviceID>34020000001310000003</DeviceID>\r\n"
        "  <Name>Parking Cam 3</Name>\r\n"
        "</Item>\r\n"
        "</DeviceList>\r\n"
        "</Response>\r\n";

    CatalogResponsePacket p1;
    CatalogResponsePacket p2;
    EXPECT_TRUE(gb28181::IsCatalogResponseXml(frag1_xml));
    EXPECT_TRUE(ParseCatalogResponseXml(frag1_xml, p1));
    EXPECT_EQ(p1.device_id, kNvr1);
    EXPECT_EQ(p1.sn, 77u);
    EXPECT_EQ(p1.sum_num, 4u);
    EXPECT_EQ(p1.items.size(), 2u); // bad-id-123 ignored
    EXPECT_EQ(p1.invalid_item_count, 1u);

    EXPECT_TRUE(ParseCatalogResponseXml(frag2_xml, p2));
    EXPECT_EQ(p2.items.size(), 1u);

    // Non-Catalog XML (Keepalive), Notify with <ResponseStatus> (must NOT match <Response>), and bad parent ID rejected.
    CatalogResponsePacket bad;
    EXPECT_TRUE(!ParseCatalogResponseXml("<Notify><CmdType>Keepalive</CmdType><DeviceID>34020000001110000001</DeviceID></Notify>", bad));
    const std::string notify_with_resp_status =
        "<Notify><CmdType>Catalog</CmdType><SN>7</SN><DeviceID>34020000001110000001</DeviceID>"
        "<ResponseStatus>OK</ResponseStatus></Notify>";
    EXPECT_TRUE(!gb28181::IsCatalogResponseXml(notify_with_resp_status));
    EXPECT_TRUE(!ParseCatalogResponseXml(notify_with_resp_status, bad));
    EXPECT_TRUE(!ParseCatalogResponseXml("<Response><CmdType>Catalog</CmdType><SN>1</SN><DeviceID>short</DeviceID><SumNum>1</SumNum></Response>", bad));

    // XML tag boundary safety (<Items>, <ItemInfo>, self-closing <Item/>) + Name length cap (128B).
    {
        const std::string long_name(200, 'X');
        const std::string tricky_xml =
            "<Response><CmdType>Catalog</CmdType><SN>55</SN><DeviceID>34020000001110000001</DeviceID><SumNum>2</SumNum>"
            "<DeviceList Num=\"2\"><Items><ItemInfo>ignore</ItemInfo><Item/>"
            "<Item attr=\"1\"><DeviceID>34020000001310000001</DeviceID><Name>" + long_name + "</Name><Status>ON</Status></Item>"
            "</Items></DeviceList></Response>";
        CatalogResponsePacket tp;
        EXPECT_TRUE(ParseCatalogResponseXml(tricky_xml, tp));
        EXPECT_EQ(tp.items.size(), 1u);
        EXPECT_EQ(tp.invalid_item_count, 1u); // self-closing <Item/> counted as invalid
        if (tp.items.size() == 1u) {
            EXPECT_EQ(tp.items[0].channel_id, kCh1);
            EXPECT_EQ(tp.items[0].name.size(), gb28181::kMaxChannelNameBytes);
        }
        // Prompt commit when valid (1) + invalid (1) == SumNum (2) without waiting for 10s timeout!
        CatalogAssembler fast_asm(10000);
        const auto fast_commit = fast_asm.AddPacket(tp, 1000);
        EXPECT_TRUE(fast_commit.has_value());
        if (fast_commit.has_value()) {
            EXPECT_EQ(fast_commit->channels.size(), 1u);
        }
    }

    // Assembler: atomic commit ONLY when SumNum=4 is reached (not after frag1).
    CatalogAssembler assembler(/*timeout_ms=*/5000);
    const auto c1 = assembler.AddPacket(p1, /*now_ms=*/1000);
    EXPECT_TRUE(!c1.has_value());
    EXPECT_EQ(assembler.PendingCount(), 1u);

    // Duplicate retransmit of frag1 does not double-count invalid_item_count or falsely complete SumNum=4.
    const auto c1_dup = assembler.AddPacket(p1, /*now_ms=*/1200);
    EXPECT_TRUE(!c1_dup.has_value());

    // Shrinking SumNum mid-assembly (e.g. corrupted fragment claiming SumNum=2) must NOT prematurely commit.
    CatalogResponsePacket p1_shrunk = p1;
    p1_shrunk.sum_num = 2;
    EXPECT_TRUE(!assembler.AddPacket(p1_shrunk, /*now_ms=*/1300).has_value());

    const auto c2 = assembler.AddPacket(p2, /*now_ms=*/1500);
    EXPECT_TRUE(c2.has_value());
    EXPECT_EQ(assembler.PendingCount(), 0u);
    if (c2.has_value()) {
        EXPECT_EQ(c2->device_id, kNvr1);
        EXPECT_EQ(c2->sn, 77u);
        EXPECT_TRUE(!c2->timed_out);
        EXPECT_EQ(c2->channels.size(), 3u);
        if (c2->channels.size() == 3u) {
            EXPECT_EQ(c2->channels[0].channel_id, kCh1);
            EXPECT_EQ(c2->channels[0].name, "Gate Cam 1");
            EXPECT_EQ(c2->channels[0].status, "ON");
            EXPECT_EQ(c2->channels[1].channel_id, kCh2);
            EXPECT_EQ(c2->channels[1].status, "OFF");
            EXPECT_EQ(c2->channels[2].channel_id, kCh3);
            EXPECT_EQ(c2->channels[2].status, "ON");
        }
    }

    // Timeout fallback: partial fragment committed when timeout expires.
    CatalogResponsePacket partial = p1;
    partial.sn = 88;
    EXPECT_TRUE(!assembler.AddPacket(partial, /*now_ms=*/2000).has_value());
    EXPECT_TRUE(assembler.CollectTimedOut(/*now_ms=*/6999).empty());
    const auto flushed = assembler.CollectTimedOut(/*now_ms=*/7000);
    EXPECT_EQ(flushed.size(), 1u);
    if (flushed.size() == 1u) {
        EXPECT_TRUE(flushed[0].timed_out);
        EXPECT_EQ(flushed[0].sn, 88u);
        EXPECT_EQ(flushed[0].channels.size(), 2u);
    }
    EXPECT_EQ(assembler.PendingCount(), 0u);

    // Multi-SN flood from one device must stay bounded at 1 pending assembly per device (no OOM).
    for (uint32_t flood_sn = 500; flood_sn < 550; ++flood_sn) {
        CatalogResponsePacket fp = p1;
        fp.sn = flood_sn;
        fp.sum_num = 10;
        EXPECT_TRUE(!assembler.AddPacket(fp, 9000).has_value());
    }
    EXPECT_EQ(assembler.PendingCount(), 1u);

    // Fixed-SN camera refresh: after ResetCompletedSn (or timeout expiry), same SN=1 commits again!
    CatalogResponsePacket fixed_sn;
    fixed_sn.device_id = kNvr2;
    fixed_sn.sn = 1;
    fixed_sn.sum_num = 1;
    fixed_sn.items = {{kCh1, "V1", "ON"}};
    EXPECT_TRUE(assembler.AddPacket(fixed_sn, 10000).has_value());
    EXPECT_TRUE(!assembler.AddPacket(fixed_sn, 10100).has_value()); // immediate dup suppressed
    assembler.ResetCompletedSn(kNvr2);
    EXPECT_TRUE(assembler.AddPacket(fixed_sn, 10200).has_value());  // fresh query resets completed SN
    EXPECT_TRUE(assembler.AddPacket(fixed_sn, 16000).has_value());  // timeout expiry also allows reuse
}

// 2. Per-device 256-channel cap protection in CatalogAssembler.
void TestChannelCap256() {
    CatalogAssembler assembler(/*timeout_ms=*/5000, kMaxChannelsPerDevice);

    CatalogResponsePacket big;
    big.device_id = kNvr1;
    big.sn = 101;
    big.sum_num = 300;
    for (int i = 0; i < 300; ++i) {
        char id_buf[32];
        std::snprintf(id_buf, sizeof(id_buf), "3402000000131000%04d", i + 1);
        big.items.push_back(ChannelInfo{id_buf, "Ch", "ON"});
    }

    const auto committed = assembler.AddPacket(big, 1000);
    EXPECT_TRUE(committed.has_value());
    if (committed.has_value()) {
        EXPECT_EQ(committed->channels.size(), kMaxChannelsPerDevice);
    }
    EXPECT_EQ(assembler.PendingCount(), 0u);

    // Late extra fragment for already-capped (device, sn=101) must NOT create a new pending entry.
    CatalogResponsePacket late;
    late.device_id = kNvr1;
    late.sn = 101;
    late.sum_num = 300;
    late.items.push_back(ChannelInfo{"34020000001310009999", "Late", "ON"});
    EXPECT_TRUE(!assembler.AddPacket(late, 1100).has_value());
    EXPECT_EQ(assembler.PendingCount(), 0u);
}

// 3. DeviceManager channel split: ResolveChannel, v1 fallback, OFF rejection,
//    cross-device collision keeps first-registered owner, renewal preserves catalog,
//    superseded/offline/deregister clears channels.
void TestDeviceManagerChannelSplitAndCollision() {
    DeviceManagerConfig cfg;
    cfg.password = "";
    cfg.keepalive_timeout_ms = 5000;
    DeviceManager dm(cfg);

    EXPECT_EQ(dm.HandleRegister(kNvr1, "10.0.0.1", 5061, std::nullopt, 3600, 1000).status_code, 200);
    EXPECT_EQ(dm.HandleRegister(kNvr2, "10.0.0.2", 5062, std::nullopt, 3600, 1000).status_code, 200);
    EXPECT_EQ(dm.HandleRegister(kIpcV1, "10.0.0.3", 5063, std::nullopt, 3600, 1000).status_code, 200);

    // v1 fallback before Catalog: resolving kIpcV1 returns parent kIpcV1 online=true.
    {
        const auto res = dm.ResolveChannel(kIpcV1);
        EXPECT_TRUE(res.has_value());
        if (res.has_value()) {
            EXPECT_EQ(res->channel_id, kIpcV1);
            EXPECT_EQ(res->parent_device_id, kIpcV1);
            EXPECT_EQ(res->peer_ip, "10.0.0.3");
            EXPECT_EQ(res->peer_port, 5063);
            EXPECT_TRUE(res->online);
        }
    }

    // NVR1 reports kCh1 (ON) and kCh2 (OFF).
    dm.UpdateDeviceChannels(kNvr1, {
        ChannelInfo{kCh1, "Cam 1", "ON"},
        ChannelInfo{kCh2, "Cam 2", "OFF"},
    });

    {
        const auto r1 = dm.ResolveChannel(kCh1);
        EXPECT_TRUE(r1.has_value());
        if (r1.has_value()) {
            EXPECT_EQ(r1->parent_device_id, kNvr1);
            EXPECT_EQ(r1->peer_ip, "10.0.0.1");
            EXPECT_EQ(r1->peer_port, 5061);
            EXPECT_TRUE(r1->online);
        }
        const auto r2 = dm.ResolveChannel(kCh2);
        EXPECT_TRUE(r2.has_value());
        if (r2.has_value()) {
            EXPECT_EQ(r2->parent_device_id, kNvr1);
            EXPECT_TRUE(!r2->online); // OFF channel marked not online -> caller returns 404
        }
        // Once NVR1 has reported Catalog, parent device ID itself (not listed as channel) no longer falls back.
        EXPECT_TRUE(!dm.ResolveChannel(kNvr1).has_value());
    }

    // Cross-device collision: NVR2 reports kCh1 (owned by NVR1) AND kIpcV1 (owned by v1 IPC) + its own kCh3 ->
    // MUST preserve NVR1 for kCh1 AND preserve v1 IPC for kIpcV1, while accepting kCh3 for NVR2!
    dm.UpdateDeviceChannels(kNvr2, {
        ChannelInfo{kCh1, "Hijack Cam 1", "ON"},
        ChannelInfo{kIpcV1, "Hijack V1 IPC", "ON"},
        ChannelInfo{kCh3, "NVR2 Cam 3", "ON"},
    });
    {
        const auto r1 = dm.ResolveChannel(kCh1);
        EXPECT_TRUE(r1.has_value());
        if (r1.has_value()) {
            EXPECT_EQ(r1->parent_device_id, kNvr1);
            EXPECT_EQ(r1->peer_ip, "10.0.0.1");
        }
        const auto r_v1 = dm.ResolveChannel(kIpcV1);
        EXPECT_TRUE(r_v1.has_value());
        if (r_v1.has_value()) {
            EXPECT_EQ(r_v1->parent_device_id, kIpcV1);
            EXPECT_EQ(r_v1->peer_ip, "10.0.0.3");
        }
        const auto r3 = dm.ResolveChannel(kCh3);
        EXPECT_TRUE(r3.has_value());
        if (r3.has_value()) {
            EXPECT_EQ(r3->parent_device_id, kNvr2);
            EXPECT_EQ(r3->peer_ip, "10.0.0.2");
        }
    }

    // UpdateDeviceChannels returns invalidated channel IDs when a channel turns OFF or is removed.
    {
        const auto inv = dm.UpdateDeviceChannels(kNvr1, {
            ChannelInfo{kCh1, "Cam 1", "OFF"},
        });
        EXPECT_EQ(inv.size(), 1u);
        if (inv.size() == 1u) {
            EXPECT_EQ(inv[0], kCh1);
        }
        // Restore kCh1 ON for subsequent renewal/supersede checks.
        dm.UpdateDeviceChannels(kNvr1, {
            ChannelInfo{kCh1, "Cam 1", "ON"},
            ChannelInfo{kCh2, "Cam 2", "OFF"},
        });
    }

    // Same-peer re-REGISTER lease renewal MUST preserve NVR1's existing Catalog!
    EXPECT_EQ(dm.HandleRegister(kNvr1, "10.0.0.1", 5061, std::nullopt, 3600, 2000).status_code, 200);
    EXPECT_TRUE(dm.ResolveChannel(kCh1).has_value());

    // Superseded re-REGISTER from a NEW peer IP clears NVR1's old channels so fresh Catalog applies.
    const auto sup = dm.HandleRegister(kNvr1, "10.0.0.99", 5069, std::nullopt, 3600, 3000);
    EXPECT_EQ(sup.status_code, 200);
    EXPECT_TRUE(sup.superseded);
    EXPECT_TRUE(!dm.ResolveChannel(kCh1).has_value());
    EXPECT_TRUE(!dm.ResolveChannel(kCh2).has_value());

    // Deregister (Expires=0) clears NVR2's channels.
    EXPECT_EQ(dm.HandleRegister(kNvr2, "10.0.0.2", 5062, std::nullopt, 0, 3100).status_code, 200);
    EXPECT_TRUE(!dm.ResolveChannel(kCh3).has_value());

    // Timeout offline clears v1 IPC fallback too.
    dm.CheckTimeouts(7000);
    EXPECT_TRUE(!dm.ResolveChannel(kIpcV1).has_value());
}

// 4. Config parsing for catalog_refresh_ms (default 0, valid uint, invalid rejected).
void TestCatalogRefreshConfig() {
    GatewayConfig cfg_def;
    std::string err;
    EXPECT_TRUE(LoadConfigFromString("password = \"\"\n", cfg_def, &err));
    EXPECT_EQ(cfg_def.catalog_refresh_ms, 0u);

    GatewayConfig cfg_set;
    EXPECT_TRUE(LoadConfigFromString("password = \"\"\ncatalog_refresh_ms = 60000\n", cfg_set, &err));
    EXPECT_EQ(cfg_set.catalog_refresh_ms, 60000u);

    GatewayConfig cfg_bad;
    EXPECT_TRUE(!LoadConfigFromString("password = \"\"\ncatalog_refresh_ms = abc\n", cfg_bad, &err));
}

} // namespace

int main() {
    TestCatalogXmlAndMultiPacketAssembly();
    TestChannelCap256();
    TestDeviceManagerChannelSplitAndCollision();
    TestCatalogRefreshConfig();

    if (g_failures == 0) {
        std::printf("ALL test_catalog_codec PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "test_catalog_codec FAILED with %d failure(s)\n", g_failures);
    return 1;
}
