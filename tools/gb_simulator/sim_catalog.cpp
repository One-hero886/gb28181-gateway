#include "sim_catalog.h"

#include "sip/sip_message.h"

#include <algorithm>
#include <charconv>
#include <limits>

namespace gb28181 {
namespace {

constexpr std::string_view kSimChannelIdPrefix = "3402000000131";
constexpr uint32_t kMaxChannelSeq = 9999999;
constexpr size_t kChannelSeqDigits = 7;

std::string BuildCatalogFragment(std::string_view parent_device_id,
                                 const std::vector<SimChannel>& channels,
                                 uint32_t sn,
                                 size_t begin,
                                 size_t count) {
    std::string xml;
    xml.reserve(320 + count * 160);
    xml += "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n";
    xml += "<Response>\r\n";
    xml += "<CmdType>Catalog</CmdType>\r\n";
    xml += "<SN>";
    xml += std::to_string(sn);
    xml += "</SN>\r\n";
    xml += "<DeviceID>";
    xml.append(parent_device_id.data(), parent_device_id.size());
    xml += "</DeviceID>\r\n";
    xml += "<SumNum>";
    xml += std::to_string(channels.size());
    xml += "</SumNum>\r\n";
    xml += "<DeviceList Num=\"";
    xml += std::to_string(count);
    xml += "\">\r\n";
    for (size_t i = 0; i < count; ++i) {
        const SimChannel& ch = channels[begin + i];
        xml += "<Item>\r\n";
        xml += "<DeviceID>";
        xml += ch.channel_id;
        xml += "</DeviceID>\r\n";
        xml += "<Name>";
        xml += ch.name;
        xml += "</Name>\r\n";
        xml += "<Status>";
        xml += ch.status;
        xml += "</Status>\r\n";
        xml += "</Item>\r\n";
    }
    xml += "</DeviceList>\r\n";
    xml += "</Response>\r\n";
    return xml;
}

} // namespace

bool IsSimCatalogEnabled(uint32_t channels) {
    return channels >= 2;
}

std::string MakeSimChannelId(uint32_t seq) {
    if (seq == 0 || seq > kMaxChannelSeq) {
        return {};
    }
    const std::string digits = std::to_string(seq);
    std::string id;
    id.reserve(kSimChannelIdPrefix.size() + kChannelSeqDigits);
    id.append(kSimChannelIdPrefix.data(), kSimChannelIdPrefix.size());
    id.append(kChannelSeqDigits - digits.size(), '0');
    id += digits;
    return id;
}

std::vector<SimChannel> BuildSimChannels(std::string_view parent_device_id,
                                         uint32_t channel_count) {
    if (!IsValidDeviceId(parent_device_id)) {
        return {};
    }
    if (channel_count < 1 || channel_count > kSimMaxChannels) {
        return {};
    }
    const std::string parent(parent_device_id);
    std::vector<SimChannel> out;
    out.reserve(channel_count);
    uint32_t seq = 1;
    uint32_t display_index = 1;
    while (out.size() < channel_count) {
        if (seq > kMaxChannelSeq) {
            return {};
        }
        std::string id = MakeSimChannelId(seq);
        ++seq;
        if (id.empty()) {
            return {};
        }
        if (id == parent) {
            continue;
        }
        out.push_back(SimChannel{id, "Sim Channel " + std::to_string(display_index), "ON"});
        ++display_index;
    }
    return out;
}

std::vector<std::string> BuildSimCatalogFragments(
    std::string_view parent_device_id,
    const std::vector<SimChannel>& channels,
    uint32_t sn,
    size_t max_items_per_fragment) {
    const size_t max_items = std::max<size_t>(1, max_items_per_fragment);
    std::vector<std::string> out;
    if (channels.empty()) {
        out.push_back(BuildCatalogFragment(parent_device_id, channels, sn, 0, 0));
        return out;
    }
    out.reserve((channels.size() + max_items - 1) / max_items);
    for (size_t begin = 0; begin < channels.size(); begin += max_items) {
        const size_t count = std::min(max_items, channels.size() - begin);
        out.push_back(BuildCatalogFragment(parent_device_id, channels, sn, begin, count));
    }
    return out;
}

std::optional<uint32_t> ParseSimCatalogQuerySn(std::string_view body) {
    if (body.find("<Query") == std::string_view::npos) {
        return std::nullopt;
    }
    const auto cmd_type = ExtractXmlTag(body, "CmdType");
    if (!cmd_type || *cmd_type != "Catalog") {
        return std::nullopt;
    }
    const auto sn_str = ExtractXmlTag(body, "SN");
    if (!sn_str || sn_str->empty()) {
        return std::nullopt;
    }
    for (char c : *sn_str) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    uint64_t value = 0;
    const char* begin = sn_str->data();
    const char* end = begin + sn_str->size();
    const auto res = std::from_chars(begin, end, value);
    if (res.ec != std::errc{} || res.ptr != end ||
        value > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(value);
}

} // namespace gb28181
