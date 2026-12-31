#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gb28181 {

// RFC 4648 standard Base64 encoder (with '=' padding, zero external dependencies).
std::string Base64Encode(const uint8_t* data, size_t len);
std::string Base64Encode(const std::vector<uint8_t>& data);

} // namespace gb28181
