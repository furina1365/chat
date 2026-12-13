#pragma once

#include "HttpSupport.hpp"

namespace chat::detail
{
inline std::string UploadName(const Json &query)
{
  auto name = DecodeQuery(String(query, "name"));
  if (name.empty() || name.size() > 255 ||
      std::any_of(name.begin(), name.end(), [](unsigned char byte) {
        return byte < 32 || byte == 127 || byte == '/' || byte == '\\';
      }))
    throw std::invalid_argument("name");
  ValidateUtf8(name);
  return name;
}

inline std::string DownloadDisposition(const std::string &name)
{
  constexpr std::string_view digits = "0123456789ABCDEF";
  std::string encoded = "attachment; filename=\"download\"; filename*=UTF-8''";
  for (const unsigned char byte : name)
  {
    if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
        (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-' || byte == '~')
      encoded.push_back(static_cast<char>(byte));
    else
    {
      encoded.push_back('%');
      encoded.push_back(digits[byte >> 4]);
      encoded.push_back(digits[byte & 15]);
    }
  }
  return encoded;
}
} // namespace chat::detail
