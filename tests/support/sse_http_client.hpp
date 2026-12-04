#pragma once

#include "http_client.hpp"

#include <charconv>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace chat::test
{
using SseFrame = std::map<std::string, std::string, std::less<>>;

inline std::string DecodeChunks(std::string_view wire)
{
  const auto ReadLine = [&wire]() {
    const auto end = wire.find("\r\n");
    if (end == wire.npos)
      throw std::runtime_error("missing or incomplete HTTP chunk line");
    const auto line = wire.substr(0, end);
    wire.remove_prefix(end + 2);
    return line;
  };

  std::string body;
  for (;;)
  {
    const auto line = ReadLine();
    const auto hex = line.substr(0, line.find(';'));
    std::size_t size = 0;
    const auto parsed = std::from_chars(hex.data(), hex.data() + hex.size(), size, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != hex.data() + hex.size())
      throw std::runtime_error("missing or malformed HTTP chunk size");
    if (size == 0)
    {
      for (auto trailer = ReadLine(); !trailer.empty(); trailer = ReadLine())
      {
        if (trailer.find(':') == trailer.npos)
          throw std::runtime_error("malformed final HTTP chunk trailer");
      }
      return body;
    }
    if (wire.size() < size || wire.substr(size, 2) != "\r\n")
      throw std::runtime_error("incomplete HTTP chunk payload or delimiter");
    body.append(wire.substr(0, size));
    wire.remove_prefix(size + 2);
  }
}

inline std::vector<SseFrame> ReadChunkedSse(const Response &response)
{
  if (response.status != 200 || response.Header("Transfer-Encoding") != "chunked" ||
      response.Header("Content-Type").compare(0, 17, "text/event-stream") != 0)
    throw std::runtime_error("expected HTTP 200 with a chunked SSE body");

  const auto body = DecodeChunks(response.body);
  std::string_view remaining(body);
  std::vector<SseFrame> events;
  SseFrame current;
  while (!remaining.empty())
  {
    const auto end = remaining.find('\n');
    if (end == remaining.npos)
      throw std::runtime_error("SSE ended mid-event");
    auto line = remaining.substr(0, end);
    remaining.remove_prefix(end + 1);
    if (!line.empty() && line.back() == '\r')
      line.remove_suffix(1);
    if (line.empty())
    {
      if (!current.empty())
      {
        events.push_back(std::move(current));
        current.clear();
      }
      continue;
    }
    const auto separator = line.find(':');
    if (separator == line.npos)
      continue;
    auto value = line.substr(separator + 1);
    const auto start = value.find_first_not_of(" \t\r\v\f");
    if (start == value.npos)
      value = {};
    else
      value = value.substr(start, value.find_last_not_of(" \t\r\v\f") - start + 1);
    current[separator == 0 ? "comment" : std::string(line.substr(0, separator))] = value;
  }
  if (!current.empty())
    throw std::runtime_error("SSE ended mid-event");
  return events;
}
} // namespace chat::test
