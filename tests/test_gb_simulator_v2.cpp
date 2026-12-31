#include "gb_simulator.h"
#include "sim_catalog.h"
#include "sip/catalog.h"
#include "sip/sip_message.h"

#include <cassert>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

constexpr const char* kParent = "34020000001320000001";

bool RunCli(std::initializer_list<const char*> args,
            gb28181::GbSimulatorConfig& cfg,
            bool& show_help,
            std::string& err) {
    std::vector<std::string> storage;
    storage.reserve(args.size() + 1);
    storage.emplace_back("gb_simulator");
    for (const char* arg : args) {
        storage.emplace_back(arg);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size());
    for (auto& s : storage) {
        argv.push_back(s.data());
    }
    cfg = gb28181::GbSimulatorConfig{};
    show_help = false;
    err.clear();
    return gb28181::ParseSimulatorCliArgs(
        static_cast<int>(argv.size()), argv.data(), cfg, show_help, err);
}

void TestChannelIdGeneration() {
    using gb28181::IsValidDeviceId;
    using gb28181::MakeSimChannelId;

    assert(MakeSimChannelId(0).empty());
    assert(MakeSimChannelId(10000000).empty());
    assert(MakeSimChannelId(1) == "34020000001310000001");
    assert(MakeSimChannelId(2) == "34020000001310000002");
    assert(MakeSimChannelId(10) == "34020000001310000010");
    assert(MakeSimChannelId(9999999) == "34020000001319999999");

    const std::string samples[] = {
        MakeSimChannelId(1), MakeSimChannelId(2), MakeSimChannelId(10), MakeSimChannelId(9999999)};
    for (const auto& id : samples) {
        assert(id.size() == 20);
        for (char c : id) {
            assert(c >= '0' && c <= '9');
        }
        assert(IsValidDeviceId(id));
    }
}

void TestBuildSimChannels() {
    using gb28181::BuildSimChannels;

    const auto ch2 = BuildSimChannels(kParent, 2);
    assert(ch2.size() == 2);
    assert(ch2[0].channel_id == "34020000001310000001");
    assert(ch2[0].name == "Sim Channel 1");
    assert(ch2[0].status == "ON");
    assert(ch2[1].channel_id == "34020000001310000002");
    assert(ch2[1].name == "Sim Channel 2");
    assert(ch2[1].status == "ON");

    // Parent device_id within the channel ID range must be skipped.
    const auto conflict = BuildSimChannels("34020000001310000001", 2);
    assert(conflict.size() == 2);
    assert(conflict[0].channel_id == "34020000001310000002");
    assert(conflict[0].name == "Sim Channel 1");
    assert(conflict[1].channel_id == "34020000001310000003");
    assert(conflict[1].name == "Sim Channel 2");

    assert(BuildSimChannels("not-20-digits", 2).empty());
    assert(BuildSimChannels(kParent, 0).empty());
    assert(BuildSimChannels(kParent, 257).empty());
}

void TestCatalogFragmentsFixedSample() {
    using gb28181::BuildSimCatalogFragments;
    using gb28181::BuildSimChannels;
    using gb28181::CatalogAssembler;
    using gb28181::CatalogResponsePacket;
    using gb28181::ParseCatalogResponseXml;

    const auto channels = BuildSimChannels(kParent, 2);
    const auto fragments = BuildSimCatalogFragments(kParent, channels, 7, gb28181::kSimCatalogFragmentSize);
    assert(fragments.size() == 2);

    const std::string expected_frag1 =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Response>\r\n"
        "<CmdType>Catalog</CmdType>\r\n"
        "<SN>7</SN>\r\n"
        "<DeviceID>34020000001320000001</DeviceID>\r\n"
        "<SumNum>2</SumNum>\r\n"
        "<DeviceList Num=\"1\">\r\n"
        "<Item>\r\n"
        "<DeviceID>34020000001310000001</DeviceID>\r\n"
        "<Name>Sim Channel 1</Name>\r\n"
        "<Status>ON</Status>\r\n"
        "</Item>\r\n"
        "</DeviceList>\r\n"
        "</Response>\r\n";
    const std::string expected_frag2 =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Response>\r\n"
        "<CmdType>Catalog</CmdType>\r\n"
        "<SN>7</SN>\r\n"
        "<DeviceID>34020000001320000001</DeviceID>\r\n"
        "<SumNum>2</SumNum>\r\n"
        "<DeviceList Num=\"1\">\r\n"
        "<Item>\r\n"
        "<DeviceID>34020000001310000002</DeviceID>\r\n"
        "<Name>Sim Channel 2</Name>\r\n"
        "<Status>ON</Status>\r\n"
        "</Item>\r\n"
        "</DeviceList>\r\n"
        "</Response>\r\n";
    assert(fragments[0] == expected_frag1);
    assert(fragments[1] == expected_frag2);

    for (size_t i = 0; i < fragments.size(); ++i) {
        const std::string& xml = fragments[i];
        assert(xml.rfind("<?xml version=\"1.0\" encoding=\"GB2312\"?>", 0) == 0);
        assert(xml.find("<Response>") != std::string::npos);
        assert(xml.find("<CmdType>Catalog</CmdType>") != std::string::npos);
        assert(xml.find("<SN>7</SN>") != std::string::npos);
        assert(xml.find("<DeviceID>34020000001320000001</DeviceID>") != std::string::npos);
        assert(xml.find("<SumNum>2</SumNum>") != std::string::npos);
        assert(xml.find("<SumNum>") < xml.find("<DeviceList"));
        assert(xml.find("<DeviceList Num=\"1\">") != std::string::npos);
        assert(xml.find("<Status>ON</Status>") != std::string::npos);
        if (i == 0) {
            assert(xml.find("<DeviceID>34020000001310000001</DeviceID>") != std::string::npos);
            assert(xml.find("<Name>Sim Channel 1</Name>") != std::string::npos);
        } else {
            assert(xml.find("<DeviceID>34020000001310000002</DeviceID>") != std::string::npos);
            assert(xml.find("<Name>Sim Channel 2</Name>") != std::string::npos);
        }
    }

    // Cross-check with gateway Catalog parser and fragment assembler.
    CatalogResponsePacket pkt1;
    CatalogResponsePacket pkt2;
    assert(ParseCatalogResponseXml(fragments[0], pkt1));
    assert(pkt1.device_id == kParent);
    assert(pkt1.sn == 7);
    assert(pkt1.sum_num == 2);
    assert(pkt1.items.size() == 1);
    assert(pkt1.invalid_item_count == 0);
    assert(pkt1.items[0].channel_id == "34020000001310000001");
    assert(pkt1.items[0].name == "Sim Channel 1");
    assert(pkt1.items[0].status == "ON");

    assert(ParseCatalogResponseXml(fragments[1], pkt2));
    assert(pkt2.device_id == kParent);
    assert(pkt2.sn == 7);
    assert(pkt2.sum_num == 2);
    assert(pkt2.items.size() == 1);
    assert(pkt2.invalid_item_count == 0);
    assert(pkt2.items[0].channel_id == "34020000001310000002");
    assert(pkt2.items[0].name == "Sim Channel 2");
    assert(pkt2.items[0].status == "ON");

    CatalogAssembler assembler(10000, 256);
    const auto commit1 = assembler.AddPacket(pkt1, 1000);
    assert(!commit1.has_value());
    const auto commit2 = assembler.AddPacket(pkt2, 2000);
    assert(commit2.has_value());
    assert(commit2->device_id == kParent);
    assert(commit2->sn == 7);
    assert(!commit2->timed_out);
    assert(commit2->channels.size() == 2);
    assert(commit2->channels[0].channel_id == "34020000001310000001");
    assert(commit2->channels[1].channel_id == "34020000001310000002");
}

void TestCatalogFragmentsBoundaries() {
    using gb28181::BuildSimCatalogFragments;
    using gb28181::BuildSimChannels;
    using gb28181::CatalogAssembler;
    using gb28181::CatalogResponsePacket;
    using gb28181::ParseCatalogResponseXml;

    // 5 channels, 2 items per fragment -> 3 fragments with Num="2","2","1".
    const auto channels5 = BuildSimChannels(kParent, 5);
    const auto fragments5 = BuildSimCatalogFragments(kParent, channels5, 7, 2);
    assert(fragments5.size() == 3);
    assert(fragments5[0].find("<SumNum>5</SumNum>") != std::string::npos);
    assert(fragments5[1].find("<SumNum>5</SumNum>") != std::string::npos);
    assert(fragments5[2].find("<SumNum>5</SumNum>") != std::string::npos);
    assert(fragments5[0].find("<DeviceList Num=\"2\">") != std::string::npos);
    assert(fragments5[1].find("<DeviceList Num=\"2\">") != std::string::npos);
    assert(fragments5[2].find("<DeviceList Num=\"1\">") != std::string::npos);

    CatalogAssembler assembler5(10000, 256);
    std::optional<gb28181::CatalogCommit> commit5;
    for (size_t i = 0; i < fragments5.size(); ++i) {
        CatalogResponsePacket pkt;
        assert(ParseCatalogResponseXml(fragments5[i], pkt));
        assert(pkt.sum_num == 5);
        assert(!pkt.items.empty());
        const auto commit = assembler5.AddPacket(pkt, 3000 + i);
        if (i + 1 < fragments5.size()) {
            assert(!commit.has_value());
        } else {
            assert(commit.has_value());
            commit5 = commit;
        }
    }
    assert(commit5.has_value());
    assert(commit5->channels.size() == 5);
    for (size_t i = 0; i < 5; ++i) {
        assert(commit5->channels[i].channel_id == channels5[i].channel_id);
    }

    // max_items_per_fragment == 0 behaves as 1.
    const auto channels2 = BuildSimChannels(kParent, 2);
    const auto fragments_zero = BuildSimCatalogFragments(kParent, channels2, 7, 0);
    assert(fragments_zero.size() == 2);
    for (const auto& xml : fragments_zero) {
        assert(xml.find("<DeviceList Num=\"1\">") != std::string::npos);
    }

    // Empty channel list -> single fragment with SumNum=0 and Num="0".
    const auto empty_frags = BuildSimCatalogFragments(kParent, {}, 7);
    assert(empty_frags.size() == 1);
    assert(empty_frags[0].find("<SumNum>0</SumNum>") != std::string::npos);
    assert(empty_frags[0].find("<DeviceList Num=\"0\">") != std::string::npos);

    CatalogResponsePacket empty_pkt;
    assert(ParseCatalogResponseXml(empty_frags[0], empty_pkt));
    assert(empty_pkt.sum_num == 0);
    assert(empty_pkt.items.empty());
    CatalogAssembler empty_assembler(10000, 256);
    const auto empty_commit = empty_assembler.AddPacket(empty_pkt, 4000);
    assert(empty_commit.has_value());
    assert(empty_commit->channels.empty());
    assert(!empty_commit->timed_out);
}

void TestParseSimCatalogQuerySn() {
    using gb28181::BuildCatalogQueryXml;
    using gb28181::ParseSimCatalogQuerySn;

    const auto sn7 = ParseSimCatalogQuerySn(BuildCatalogQueryXml(kParent, 7));
    assert(sn7.has_value() && *sn7 == 7u);
    const auto sn0 = ParseSimCatalogQuerySn(BuildCatalogQueryXml(kParent, 0));
    assert(sn0.has_value() && *sn0 == 0u);

    const std::string keepalive =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Notify>\r\n"
        "<CmdType>Keepalive</CmdType>\r\n"
        "<SN>3</SN>\r\n"
        "<DeviceID>34020000001320000001</DeviceID>\r\n"
        "<Status>OK</Status>\r\n"
        "</Notify>\r\n";
    assert(!ParseSimCatalogQuerySn(keepalive).has_value());

    const std::string device_info =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Query>\r\n"
        "<CmdType>DeviceInfo</CmdType>\r\n"
        "<SN>9</SN>\r\n"
        "</Query>\r\n";
    assert(!ParseSimCatalogQuerySn(device_info).has_value());

    const std::string query_no_sn =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Query>\r\n"
        "<CmdType>Catalog</CmdType>\r\n"
        "</Query>\r\n";
    assert(!ParseSimCatalogQuerySn(query_no_sn).has_value());

    const std::string bad_sn_bodies[] = {
        "<Query>\r\n<CmdType>Catalog</CmdType>\r\n<SN></SN>\r\n</Query>\r\n",
        "<Query>\r\n<CmdType>Catalog</CmdType>\r\n<SN>abc</SN>\r\n</Query>\r\n",
        "<Query>\r\n<CmdType>Catalog</CmdType>\r\n<SN>-1</SN>\r\n</Query>\r\n",
        "<Query>\r\n<CmdType>Catalog</CmdType>\r\n<SN>+7</SN>\r\n</Query>\r\n",
        "<Query>\r\n<CmdType>Catalog</CmdType>\r\n<SN>4294967296</SN>\r\n</Query>\r\n",
        "",
    };
    for (const auto& body : bad_sn_bodies) {
        assert(!ParseSimCatalogQuerySn(body).has_value());
    }

    const auto sn_max = ParseSimCatalogQuerySn(
        "<Query>\r\n<CmdType>Catalog</CmdType>\r\n<SN>4294967295</SN>\r\n</Query>\r\n");
    assert(sn_max.has_value() && *sn_max == 4294967295u);
}

void TestCatalogEnabledGate() {
    using gb28181::IsSimCatalogEnabled;
    assert(!IsSimCatalogEnabled(0));
    assert(!IsSimCatalogEnabled(1));
    assert(IsSimCatalogEnabled(2));
    assert(IsSimCatalogEnabled(3));
    assert(IsSimCatalogEnabled(256));
}

void TestCliParsing() {
    gb28181::GbSimulatorConfig cfg;
    bool help = false;
    std::string err;

    assert(RunCli({}, cfg, help, err));
    assert(!help);
    assert(err.empty());
    assert(cfg.channels == 1);
    assert(cfg.tcp_framing == gb28181::SimTcpFraming::Normal);

    assert(RunCli({"--channels", "2"}, cfg, help, err));
    assert(cfg.channels == 2);
    assert(RunCli({"--channels", "256"}, cfg, help, err));
    assert(cfg.channels == 256);

    assert(RunCli({"--tcp-framing", "normal"}, cfg, help, err));
    assert(cfg.tcp_framing == gb28181::SimTcpFraming::Normal);
    assert(RunCli({"--tcp-framing", "coalesce"}, cfg, help, err));
    assert(cfg.tcp_framing == gb28181::SimTcpFraming::Coalesce);
    assert(RunCli({"--tcp-framing", "split"}, cfg, help, err));
    assert(cfg.tcp_framing == gb28181::SimTcpFraming::Split);
    assert(!RunCli({"--tcp-framing", "fast"}, cfg, help, err));
    assert(err.rfind("invalid --tcp-framing", 0) == 0);
    assert(!RunCli({"--tcp-framing"}, cfg, help, err));
    assert(err == "missing value after --tcp-framing");

    const char* invalid_channels[] = {"0", "257", "-1", "abc"};
    for (const char* value : invalid_channels) {
        assert(!RunCli({"--channels", value}, cfg, help, err));
        assert(err.rfind("invalid --channels", 0) == 0);
    }

    assert(!RunCli({"--channels"}, cfg, help, err));
    assert(err == "missing value after --channels");

    assert(RunCli({"--server-port", "15060", "--start-seq", "65520", "--reorder", "15",
                   "--seed", "42", "--channels", "2", "--no-rtp"},
                  cfg, help, err));
    assert(cfg.server_port == 15060);
    assert(cfg.start_seq == 65520);
    assert(cfg.reorder_pct == 15);
    assert(cfg.seed == 42);
    assert(cfg.channels == 2);
    assert(cfg.no_rtp);

    assert(RunCli({"--help"}, cfg, help, err));
    assert(help);
}

} // namespace

int main() {
    TestChannelIdGeneration();
    TestBuildSimChannels();
    TestCatalogFragmentsFixedSample();
    TestCatalogFragmentsBoundaries();
    TestParseSimCatalogQuerySn();
    TestCatalogEnabledGate();
    TestCliParsing();

    std::cout << "test_gb_simulator_v2 PASSED\n";
    return 0;
}
