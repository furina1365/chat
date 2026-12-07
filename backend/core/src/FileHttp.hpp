#pragma once

#include "HttpSupport.hpp"

namespace chat::detail
{
inline int HexDigit(char digit)
{
  if (digit >= '0' && digit <= '9') return digit - '0';
  if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
  if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
  return -1;
}

inline std::string DecodeQuery(const std::string &value)
{
  std::string decoded;
  for (std::size_t i = 0; i < value.size(); ++i)
  {
    if (value[i] == '%')
    {
      if (i + 2 >= value.size()) throw std::invalid_argument("query");
      const auto high = HexDigit(value[i + 1]);
      const auto low = HexDigit(value[i + 2]);
      if (high < 0 || low < 0) throw std::invalid_argument("query");
      decoded.push_back(static_cast<char>(high * 16 + low));
      i += 2;
    }
    else
      decoded.push_back(value[i] == '+' ? ' ' : value[i]);
  }
  return decoded;
}

inline void ValidateUtf8(const std::string &value) { Json(value).dump(); }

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
