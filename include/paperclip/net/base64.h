// paperclip/include/paperclip/net/base64.h
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pc {
std::string base64Encode(const uint8_t* data, size_t len);
std::string base64Encode(const std::vector<uint8_t>& data);
std::vector<uint8_t> base64Decode(const std::string& text);
}  // namespace pc
