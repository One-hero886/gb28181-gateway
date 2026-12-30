#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace gb28181 {

// RFC 1321 MD5 returning 32 lowercase hex characters.
std::string Md5Hex(const uint8_t* data, size_t len);
std::string Md5Hex(std::string_view input);

} // namespace gb28181
