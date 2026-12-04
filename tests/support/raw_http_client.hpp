#pragma once

#include "http_client.hpp"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <charconv>
#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace chat::test
{
namespace raw
{
class Socket
{
public:
  Socket() : fd_(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0))
  {
    if (fd_ < 0)
      throw std::system_error(errno, std::generic_category(), "HTTP test socket");
  }

  ~Socket() { close(fd_); }
  Socket(const Socket &) = delete;
  Socket &operator=(const Socket &) = delete;
  int fd() const { return fd_; }

private:
  int fd_;
};

inline void CheckSocketCall(int result, const char *description)
{
  if (result < 0)
    throw std::system_error(errno, std::generic_category(), description);
}

inline void Send(int fd, std::string_view bytes)
{
  while (!bytes.empty())
  {
    const auto sent = send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (sent <= 0)
      throw std::system_error(sent < 0 ? errno : EPIPE, std::generic_category(), "send HTTP test request");
    bytes.remove_prefix(static_cast<std::size_t>(sent));
  }
}
} // namespace raw

// Leaves the response bodies as received on the wire, including chunked encoding.
inline Response RequestRaw(std::uint16_t port, std::string_view bytes, bool fragment = false, bool half_close = false)
{
  raw::Socket peer;
  const timeval timeout{5, 0};
  raw::CheckSocketCall(setsockopt(peer.fd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)), "set HTTP send timeout");
  raw::CheckSocketCall(setsockopt(peer.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), "set HTTP receive timeout");
  if (fragment)
  {
    const int no_delay = 1;
    raw::CheckSocketCall(setsockopt(peer.fd(), IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay)), "set TCP_NODELAY");
  }
  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  endpoint.sin_port = htons(port);
  raw::CheckSocketCall(connect(peer.fd(), reinterpret_cast<const sockaddr *>(&endpoint), sizeof(endpoint)), "connect to HTTP test server");

  if (fragment)
  {
    for (const char &byte : bytes)
      raw::Send(peer.fd(), std::string_view(&byte, 1));
  }
  else
  {
    raw::Send(peer.fd(), bytes);
  }
  if (half_close)
    raw::CheckSocketCall(shutdown(peer.fd(), SHUT_WR), "half-close HTTP test connection");

  std::string wire;
  char buffer[4096];
  for (;;)
  {
    const auto count = recv(peer.fd(), buffer, sizeof(buffer), 0);
    raw::CheckSocketCall(static_cast<int>(count), "read HTTP response until connection closes");
    if (count == 0)
      break;
    wire.append(buffer, static_cast<std::size_t>(count));
    if (wire.size() > 5 * 1024 * 1024)
      throw std::runtime_error("HTTP integration response exceeds its test limit");
  }
  const auto boundary = wire.find("\r\n\r\n");
  if (boundary == wire.npos || boundary < 12 || wire.compare(0, 9, "HTTP/1.1 ") != 0)
    throw std::runtime_error("HTTP response missing status line or header delimiter");
  long status = 0;
  const auto parsed = std::from_chars(wire.data() + 9, wire.data() + 12, status);
  if (parsed.ec != std::errc{} || parsed.ptr != wire.data() + 12)
    throw std::runtime_error("HTTP response has an invalid status code");
  return {status, wire.substr(0, boundary), wire.substr(boundary + 4)};
}
} // namespace chat::test
