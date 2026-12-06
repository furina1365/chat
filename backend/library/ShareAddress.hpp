#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace library
{
std::string ParseShareBaseUrl(const std::string &url);
bool IsLocalShareAuthority(std::string_view authority);
std::vector<std::string> LanShareOrigins(const std::string &listen_host, std::uint16_t port);
} // namespace library
