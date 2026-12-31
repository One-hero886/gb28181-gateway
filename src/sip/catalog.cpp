#include "sip/catalog.h"

#include "sip/sip_message.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>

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

std::string NormalizeChannelStatus(std::string_view raw) {
    raw = Trim(raw);
    std::string upper;
    upper.reserve(raw.size());
    for (char c : raw) {
        upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    if (upper == "OFF" || upper == "OFFLINE") {
        return "OFF";
    }
    return "ON";
}

// Truncates name to at most max_bytes without cutting inside a UTF-8 continuation sequence.
std::string CapChannelName(std::string_view raw, size_t max_bytes = kMaxChannelNameBytes) {
    raw = Trim(raw);
    if (raw.size() <= max_bytes) {
        return std::string(raw);
    }
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(raw[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    if (cut == 0) {
        cut = max_bytes;
    }
    return std::string(raw.substr(0, cut));
}

bool IsTagBoundaryChar(char c) {
    return c == '>' || c == '/' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Finds "<tag" followed by a valid XML tag boundary char (avoids matching "<Items>" for "<Item>").
size_t FindOpenTag(std::string_view xml, std::string_view tag, size_t from = 0) {
    std::string needle;
    needle.reserve(1 + tag.size());
    needle.push_back('<');
    needle.append(tag.data(), tag.size());

    size_t pos = from;
    while (pos < xml.size()) {
        const size_t hit = xml.find(needle, pos);
        if (hit == std::string_view::npos) {
            return std::string_view::npos;
        }
        const size_t after = hit + needle.size();
        if (after < xml.size() && IsTagBoundaryChar(xml[after])) {
            return hit;
        }
        pos = hit + 1;
    }
    return std::string_view::npos;
}

} // namespace

std::string BuildCatalogQueryXml(std::string_view device_id, uint32_t sn) {
    std::string xml;
    xml.reserve(160);
    xml += "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n";
    xml += "<Query>\r\n";
    xml += "<CmdType>Catalog</CmdType>\r\n";
    xml += "<SN>";
    xml += std::to_string(sn);
    xml += "</SN>\r\n";
    xml += "<DeviceID>";
    xml.append(device_id.data(), device_id.size());
    xml += "</DeviceID>\r\n";
    xml += "</Query>\r\n";
    return xml;
}

bool IsCatalogResponseXml(std::string_view xml) {
    const size_t resp_pos = FindOpenTag(xml, "Response", 0);
    if (resp_pos == std::string_view::npos) {
        return false;
    }
    const size_t list_pos = FindOpenTag(xml, "DeviceList", resp_pos);
    const std::string_view header = (list_pos == std::string_view::npos)
                                        ? xml.substr(resp_pos)
                                        : xml.substr(resp_pos, list_pos - resp_pos);
    const auto cmd_type = ExtractXmlTag(header, "CmdType");
    return cmd_type.has_value() && *cmd_type == "Catalog";
}

bool ParseCatalogResponseXml(std::string_view xml, CatalogResponsePacket& out) {
    out = CatalogResponsePacket{};
    if (xml.empty()) {
        return false;
    }

    const size_t resp_pos = FindOpenTag(xml, "Response", 0);
    if (resp_pos == std::string_view::npos) {
        return false;
    }

    const size_t list_pos = FindOpenTag(xml, "DeviceList", resp_pos);
    const std::string_view header = (list_pos == std::string_view::npos)
                                        ? xml.substr(resp_pos)
                                        : xml.substr(resp_pos, list_pos - resp_pos);

    const auto cmd_type = ExtractXmlTag(header, "CmdType");
    if (!cmd_type || *cmd_type != "Catalog") {
        return false;
    }

    const auto device_id = ExtractXmlTag(header, "DeviceID");
    if (!device_id || !IsValidDeviceId(*device_id)) {
        return false;
    }

    const auto sn_str = ExtractXmlTag(header, "SN");
    uint32_t sn = 0;
    if (!sn_str || !ParseUint(*sn_str, sn)) {
        return false;
    }

    const auto sum_str = ExtractXmlTag(header, "SumNum");
    size_t sum_num = 0;
    if (!sum_str || !ParseUint(*sum_str, sum_num)) {
        return false;
    }

    out.device_id = *device_id;
    out.sn = sn;
    out.sum_num = sum_num;

    if (list_pos == std::string_view::npos) {
        return true;
    }

    const std::string_view list_view = xml.substr(list_pos);
    size_t pos = 0;
    while (pos < list_view.size()) {
        const size_t item_start = FindOpenTag(list_view, "Item", pos);
        if (item_start == std::string_view::npos) {
            break;
        }
        const size_t open_end = list_view.find('>', item_start + 5);
        if (open_end == std::string_view::npos) {
            break;
        }
        // Skip self-closing <Item/> tags safely without desynchronizing the scan.
        if (open_end > item_start && list_view[open_end - 1] == '/') {
            pos = open_end + 1;
            ++out.invalid_item_count;
            continue;
        }
        const size_t item_end = list_view.find("</Item>", open_end + 1);
        if (item_end == std::string_view::npos) {
            break;
        }

        const std::string_view item_body = list_view.substr(open_end + 1, item_end - (open_end + 1));
        pos = item_end + 7;

        const auto ch_id = ExtractXmlTag(item_body, "DeviceID");
        if (!ch_id || !IsValidDeviceId(*ch_id)) {
            ++out.invalid_item_count;
            continue;
        }

        ChannelInfo ch;
        ch.channel_id = *ch_id;
        if (const auto name = ExtractXmlTag(item_body, "Name")) {
            ch.name = CapChannelName(*name);
        }
        if (const auto status = ExtractXmlTag(item_body, "Status")) {
            ch.status = NormalizeChannelStatus(*status);
        } else {
            ch.status = "ON";
        }
        out.items.push_back(std::move(ch));
    }

    return true;
}

CatalogAssembler::CatalogAssembler(uint64_t timeout_ms, size_t max_channels_per_device)
    : timeout_ms_(timeout_ms),
      max_channels_per_device_(std::max<size_t>(1, max_channels_per_device)) {}

std::optional<CatalogCommit> CatalogAssembler::AddPacket(const CatalogResponsePacket& pkt, uint64_t now_ms) {
    if (!IsValidDeviceId(pkt.device_id)) {
        return std::nullopt;
    }

    auto done_it = completed_sn_by_device_.find(pkt.device_id);
    if (done_it != completed_sn_by_device_.end()) {
        if (now_ms >= done_it->second.completed_at_ms &&
            (now_ms - done_it->second.completed_at_ms) >= timeout_ms_) {
            completed_sn_by_device_.erase(done_it);
        } else if (done_it->second.sn == pkt.sn) {
            return std::nullopt;
        }
    }

    if (pkt.sum_num == 0) {
        pending_.erase(pkt.device_id);
        completed_sn_by_device_[pkt.device_id] = CompletedSn{pkt.sn, now_ms};
        return CatalogCommit{pkt.device_id, pkt.sn, {}, false};
    }

    auto it = pending_.find(pkt.device_id);
    if (it == pending_.end()) {
        if (pending_.size() >= kMaxPendingCatalogAssemblies) {
            return std::nullopt;
        }
        PendingCatalog entry;
        entry.device_id = pkt.device_id;
        entry.sn = pkt.sn;
        entry.sum_num = pkt.sum_num;
        entry.last_update_ms = now_ms;
        it = pending_.emplace(pkt.device_id, std::move(entry)).first;
    } else if (it->second.sn != pkt.sn) {
        // One active pending assembly per device: a new SN replaces the stale incomplete assembly.
        it->second.sn = pkt.sn;
        it->second.sum_num = pkt.sum_num;
        it->second.ignored_invalid_count = 0;
        it->second.last_update_ms = now_ms;
        it->second.items_by_id.clear();
    } else {
        // Never allow SumNum to shrink mid-assembly due to a malformed/corrupted fragment.
        it->second.sum_num = std::max(it->second.sum_num, pkt.sum_num);
        it->second.last_update_ms = now_ms;
    }

    auto& items_map = it->second.items_by_id;
    size_t newly_added = 0;
    for (const auto& ch : pkt.items) {
        if (!IsValidDeviceId(ch.channel_id)) {
            continue;
        }
        ChannelInfo clean = ch;
        clean.name = CapChannelName(clean.name);
        clean.status = NormalizeChannelStatus(clean.status);
        auto existing = items_map.find(clean.channel_id);
        if (existing != items_map.end()) {
            existing->second = std::move(clean);
        } else if (items_map.size() < max_channels_per_device_) {
            items_map.emplace(clean.channel_id, std::move(clean));
            ++newly_added;
        }
    }

    // Count invalid items from non-duplicate fragments so SumNum including invalid items commits promptly.
    if (pkt.invalid_item_count > 0 && (newly_added > 0 || pkt.items.empty())) {
        it->second.ignored_invalid_count += pkt.invalid_item_count;
    }

    const size_t target = std::min(it->second.sum_num, max_channels_per_device_);
    if (items_map.size() >= max_channels_per_device_ ||
        items_map.size() + it->second.ignored_invalid_count >= target) {
        CatalogCommit commit;
        commit.device_id = it->second.device_id;
        commit.sn = it->second.sn;
        commit.channels = SortedChannels(items_map);
        commit.timed_out = false;

        pending_.erase(it);
        completed_sn_by_device_[pkt.device_id] = CompletedSn{pkt.sn, now_ms};
        return commit;
    }

    return std::nullopt;
}

std::vector<CatalogCommit> CatalogAssembler::CollectTimedOut(uint64_t now_ms) {
    std::vector<std::string> expired_devs;
    for (const auto& kv : pending_) {
        const auto& entry = kv.second;
        if (now_ms >= entry.last_update_ms && (now_ms - entry.last_update_ms) >= timeout_ms_) {
            expired_devs.push_back(kv.first);
        }
    }

    std::vector<CatalogCommit> out;
    out.reserve(expired_devs.size());
    for (const auto& dev_id : expired_devs) {
        auto it = pending_.find(dev_id);
        if (it == pending_.end()) {
            continue;
        }
        CatalogCommit commit;
        commit.device_id = it->second.device_id;
        commit.sn = it->second.sn;
        commit.channels = SortedChannels(it->second.items_by_id);
        commit.timed_out = true;
        completed_sn_by_device_[commit.device_id] = CompletedSn{commit.sn, now_ms};
        pending_.erase(it);
        out.push_back(std::move(commit));
    }

    std::sort(out.begin(), out.end(), [](const CatalogCommit& a, const CatalogCommit& b) {
        if (a.device_id != b.device_id) {
            return a.device_id < b.device_id;
        }
        return a.sn < b.sn;
    });
    return out;
}

void CatalogAssembler::ResetCompletedSn(const std::string& device_id) {
    completed_sn_by_device_.erase(device_id);
}

void CatalogAssembler::ClearDevice(const std::string& device_id) {
    pending_.erase(device_id);
    completed_sn_by_device_.erase(device_id);
}

size_t CatalogAssembler::PendingCount() const {
    return pending_.size();
}

std::vector<ChannelInfo> CatalogAssembler::SortedChannels(
    const std::unordered_map<std::string, ChannelInfo>& map) {
    std::vector<ChannelInfo> out;
    out.reserve(map.size());
    for (const auto& kv : map) {
        out.push_back(kv.second);
    }
    std::sort(out.begin(), out.end(), [](const ChannelInfo& a, const ChannelInfo& b) {
        return a.channel_id < b.channel_id;
    });
    return out;
}

} // namespace gb28181
