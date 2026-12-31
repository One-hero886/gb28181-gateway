#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gb28181 {

inline constexpr size_t kMaxChannelsPerDevice = 256;
inline constexpr size_t kMaxChannelNameBytes = 128;
inline constexpr size_t kMaxPendingCatalogAssemblies = 1024;

struct ChannelInfo {
    std::string channel_id;
    std::string name;
    std::string status{"ON"}; // Normalized: "ON" or "OFF"
};

struct CatalogResponsePacket {
    std::string device_id;
    uint32_t sn{0};
    size_t sum_num{0};
    size_t invalid_item_count{0};
    std::vector<ChannelInfo> items;
};

struct CatalogCommit {
    std::string device_id;
    uint32_t sn{0};
    std::vector<ChannelInfo> channels;
    bool timed_out{false};
};

// Builds GB/T 28181 MANSCDP XML body for MESSAGE (Query Catalog).
std::string BuildCatalogQueryXml(std::string_view device_id, uint32_t sn);

// True if xml is a GB/T 28181 <Response> with <CmdType>Catalog</CmdType> (excludes <Notify>).
bool IsCatalogResponseXml(std::string_view xml);

// Parses a single MESSAGE (Response Catalog) XML fragment.
// Validates <Response>, CmdType==Catalog, 20-digit parent DeviceID, SN, SumNum; ignores non-20-digit item IDs.
bool ParseCatalogResponseXml(std::string_view xml, CatalogResponsePacket& out);

// Reassembles multi-packet Catalog responses (1 active pending assembly per device_id, capped globally).
// Policy: commits atomically when SumNum (or max_channels_per_device) is reached;
// CollectTimedOut() commits partial fragments as fallback when a fragment is lost.
class CatalogAssembler {
public:
    explicit CatalogAssembler(uint64_t timeout_ms = 10000,
                              size_t max_channels_per_device = kMaxChannelsPerDevice);

    std::optional<CatalogCommit> AddPacket(const CatalogResponsePacket& pkt, uint64_t now_ms);
    std::vector<CatalogCommit> CollectTimedOut(uint64_t now_ms);
    void ResetCompletedSn(const std::string& device_id);
    void ClearDevice(const std::string& device_id);
    size_t PendingCount() const;

private:
    struct PendingCatalog {
        std::string device_id;
        uint32_t sn{0};
        size_t sum_num{0};
        size_t ignored_invalid_count{0};
        uint64_t last_update_ms{0};
        std::unordered_map<std::string, ChannelInfo> items_by_id;
    };

    struct CompletedSn {
        uint32_t sn{0};
        uint64_t completed_at_ms{0};
    };

    static std::vector<ChannelInfo> SortedChannels(const std::unordered_map<std::string, ChannelInfo>& map);

    uint64_t timeout_ms_{10000};
    size_t max_channels_per_device_{kMaxChannelsPerDevice};
    std::unordered_map<std::string, PendingCatalog> pending_; // keyed by device_id (1 active per device)
    std::unordered_map<std::string, CompletedSn> completed_sn_by_device_;
};

} // namespace gb28181
