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

} // namespace chat::test
