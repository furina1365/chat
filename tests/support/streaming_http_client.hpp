#pragma once

#include "raw_http_client.hpp"
#include <algorithm>
#include <array>
#include <map>
#include <string_view>

namespace chat::test
{
using SseFrame = std::map<std::string, std::string, std::less<>>;

class StreamingHttpConnection
{
public:
  explicit StreamingHttpConnection(std::uint16_t port, int timeout_seconds = 10, int receive_buffer = 0)
      : peer_(std::make_unique<raw::Socket>()), port_(port)
  {
    SetReceiveTimeout(timeout_seconds);
    const timeval timeout{timeout_seconds, 0};
    raw::CheckSocketCall(setsockopt(Fd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)),
                         "set HTTP send timeout");
    if (receive_buffer != 0)
      raw::CheckSocketCall(setsockopt(Fd(), SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer)),
                           "set HTTP receive buffer");
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    endpoint.sin_port = htons(port);
    raw::CheckSocketCall(connect(Fd(), reinterpret_cast<const sockaddr *>(&endpoint), sizeof(endpoint)),
                         "connect to HTTP test server");
  }

  int Fd() const { return peer_->fd(); }
  void Send(std::string_view wire) const { raw::Send(Fd(), wire); }
  void HalfClose() const { raw::CheckSocketCall(shutdown(Fd(), SHUT_WR), "half-close HTTP test connection"); }
  void Close() { peer_.reset(); }

  void SetReceiveTimeout(int seconds) const
  {
    const timeval timeout{seconds, 0};
    raw::CheckSocketCall(setsockopt(Fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)),
                         "set HTTP receive timeout");
  }

  std::uint16_t LocalPort() const
  {
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    raw::CheckSocketCall(getsockname(Fd(), reinterpret_cast<sockaddr *>(&address), &length),
                         "find HTTP client port");
    return ntohs(address.sin_port);
  }

  void Reset()
  {
    const linger immediate{1, 0};
    raw::CheckSocketCall(setsockopt(Fd(), SOL_SOCKET, SO_LINGER, &immediate, sizeof(immediate)),
                         "set TCP reset on close");
    Close();
  }

  void SendChat(std::string_view cookie, const nlohmann::json &request) const
  {
    const std::string body = request.dump();
    Send("POST /api/chat HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port_) +
         "\r\nContent-Type: application/json\r\nX-Chat-Request: 1\r\nCookie: " + std::string(cookie) +
         "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
  }

  Response ReadHeaders()
  {
    Response response;
    response.headers = ReadLine();
    const std::string_view status = response.headers;
    if (status.size() < 13 || status.substr(0, 9) != "HTTP/1.1 ")
      throw std::runtime_error("invalid HTTP status line: " + response.headers);
    const auto parsed = std::from_chars(status.data() + 9, status.data() + 12, response.status);
    if (parsed.ec != std::errc{} || parsed.ptr != status.data() + 12)
      throw std::runtime_error("invalid HTTP status code: " + response.headers);
    for (auto field = ReadLine(); field != "\r\n"; field = ReadLine())
    {
      response.headers += field;
      if (response.headers.size() > 16384)
        throw std::runtime_error("HTTP test response exceeds its header limit");
    }
    return response;
  }

  Response ReadFixedResponse()
  {
    auto response = ReadHeaders();
    if (response.status == 204)
      return response;
    const auto length = response.Header("Content-Length");
    std::size_t count = 0;
    const auto parsed = std::from_chars(length.data(), length.data() + length.size(), count);
    if (parsed.ec != std::errc{} || parsed.ptr != length.data() + length.size() || count > 5 * 1024 * 1024)
      throw std::runtime_error("invalid Content-Length in test response: " + response.headers);
    response.body = Read(count);
    return response;
  }

  std::string ReadLine()
  {
    auto delimiter = pending_.find("\r\n");
    while (delimiter == std::string::npos)
    {
      if (pending_.size() >= 8192)
        throw std::runtime_error("HTTP response line exceeds the test limit");
      if (!Receive())
        throw std::runtime_error("HTTP ended before the complete line");
      delimiter = pending_.find("\r\n");
    }
    if (delimiter >= 8192)
      throw std::runtime_error("HTTP response line exceeds the test limit");
    return Take(delimiter + 2);
  }

  std::string Read(std::size_t length)
  {
    while (pending_.size() < length)
      if (!Receive())
        throw std::runtime_error("HTTP ended before the expected bytes");
    return Take(length);
  }

  std::string ReadAvailable(std::size_t maximum)
  {
    if (pending_.empty() && !Receive())
      return {};
    return Take(std::min(maximum, pending_.size()));
  }

private:
  bool Receive()
  {
    std::array<char, 4096> bytes{};
    const auto received = recv(Fd(), bytes.data(), bytes.size(), 0);
    raw::CheckSocketCall(static_cast<int>(received), "read HTTP response");
    pending_.append(bytes.data(), static_cast<std::size_t>(received));
    return received != 0;
  }

  std::string Take(std::size_t length)
  {
    auto data = pending_.substr(0, length);
    pending_.erase(0, length);
    return data;
  }

  std::unique_ptr<raw::Socket> peer_;
  std::uint16_t port_;
  std::string pending_;
};

class SseReader
{
public:
  explicit SseReader(StreamingHttpConnection &connection) : SseReader(connection, connection.ReadHeaders()) {}

  SseReader(StreamingHttpConnection &connection, const Response &response) : connection_(connection)
  {
    if (response.status != 200 || response.Header("Transfer-Encoding") != "chunked" ||
        response.Header("Content-Type").compare(0, 17, "text/event-stream") != 0)
      throw std::runtime_error("expected HTTP 200 with a chunked SSE body. Got: " + response.headers);
  }

  std::optional<SseFrame> Next()
  {
    while (!complete_)
    {
      const auto newline = data_.find('\n');
      if (newline == std::string::npos)
      {
        data_ += NextPayload();
        if (complete_ && (!data_.empty() || !fields_.empty()))
          throw std::runtime_error("SSE ended mid-event");
        continue;
      }
      const auto line = data_.substr(0, newline);
      data_.erase(0, newline + 1);
      if (line.empty() || line == "\r")
      {
        if (!fields_.empty())
          return std::exchange(fields_, {});
        continue;
      }
      const auto delimiter = line.find(':');
      if (delimiter != std::string::npos)
      {
        const auto start = line.find_first_not_of(" \t\r\v\f", delimiter + 1);
        const auto value = start == line.npos
            ? std::string{} : line.substr(start, line.find_last_not_of(" \t\r\v\f") - start + 1);
        fields_[delimiter == 0 ? "comment" : line.substr(0, delimiter)] = value;
      }
    }
    return std::nullopt;
  }

private:
  std::string ReadChunkLine()
  {
    try { return connection_.ReadLine(); }
    catch (const std::runtime_error &error)
    {
      throw std::runtime_error("could not read HTTP chunk line: " + std::string(error.what()));
    }
  }

  std::string NextPayload()
  {
    if (remaining_ == 0)
    {
      const auto line = ReadChunkLine();
      const auto hex = std::string_view(line).substr(0, std::min(line.size() - 2, line.find(';')));
      const auto parsed = std::from_chars(hex.data(), hex.data() + hex.size(), remaining_, 16);
      if (parsed.ec != std::errc{} || parsed.ptr != hex.data() + hex.size() || remaining_ > 5 * 1024 * 1024)
        throw std::runtime_error("invalid HTTP chunk size");
      if (remaining_ == 0)
      {
        for (auto trailer = ReadChunkLine(); trailer != "\r\n"; trailer = ReadChunkLine())
          if (trailer.find(':') == trailer.npos)
            throw std::runtime_error("malformed final HTTP chunk trailer");
        complete_ = true;
        return {};
      }
    }
    const auto payload = connection_.ReadAvailable(remaining_);
    if (payload.empty())
      throw std::runtime_error("truncated HTTP chunk payload");
    remaining_ -= payload.size();
    if (remaining_ == 0 && connection_.Read(2) != "\r\n")
      throw std::runtime_error("invalid HTTP chunk delimiter");
    return payload;
  }

  StreamingHttpConnection &connection_;
  std::size_t remaining_ = 0;
  bool complete_ = false;
  SseFrame fields_;
  std::string data_;
};
} // namespace chat::test
