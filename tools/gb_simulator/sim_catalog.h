#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gb28181 {

inline constexpr uint32_t kSimDefaultChannels = 1;
inline constexpr uint32_t kSimMaxChannels = 256;
inline constexpr size_t kSimCatalogFragmentSize = 1;

struct SimChannel {
    std::string channel_id;   // 20 digits
    std::string name;         // ASCII, "Sim Channel <n>"
    std::string status{"ON"}; // "ON" or "OFF"
};

// D1 gate: only --channels >= 2 enables Catalog responses (v1 single-channel stays silent).
bool IsSimCatalogEnabled(uint32_t channels);

// 1-based 7-digit sequence appended to the fixed 13-digit prefix.
// Returns "" when seq is outside [1, 9999999].
std::string MakeSimChannelId(uint32_t seq);

// Generates channel_count channels with increasing 20-digit IDs, skipping any candidate
// equal to parent_device_id. Returns empty vector on invalid input.
std::vector<SimChannel> BuildSimChannels(std::string_view parent_device_id,
                                         uint32_t channel_count);

// One XML document per fragment; each fragment carries at most max_items_per_fragment <Item>s.
std::vector<std::string> BuildSimCatalogFragments(
    std::string_view parent_device_id,
    const std::vector<SimChannel>& channels,
    uint32_t sn,
    size_t max_items_per_fragment = kSimCatalogFragmentSize);

// Extracts <SN> from a Query Catalog body; returns nullopt for any other XML or malformed SN.
std::optional<uint32_t> ParseSimCatalogQuerySn(std::string_view body);

} // namespace gb28181
