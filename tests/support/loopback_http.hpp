#pragma once

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace chat::test
{
struct CapturedRequest
{
  std::string headers;
  std::string body;
};

struct HttpReply
{
  std::string body;
  int status = 200;
  std::string content_type = "application/json";
};

// Accepts one connection on an ephemeral loopback port. All I/O is bounded.
class LoopbackHttp
{
public:
  struct RawResponse
  {
    std::size_t requests = 1;
    bool drop_last_response = false;
  };

  explicit LoopbackHttp(const HttpReply &reply, std::function<void()> before_response = {})
      : LoopbackHttp(RawResponse{}, "HTTP/1.1 " + std::to_string(reply.status) + " OK\r\n"
                     "Content-Type: " + reply.content_type + "\r\n"
                     "Content-Length: " + std::to_string(reply.body.size()) + "\r\n"
                     "Connection: close\r\n\r\n" + reply.body, std::move(before_response)) {}

  LoopbackHttp(RawResponse raw, std::string wire_response, std::function<void()> before_response = {})
  {
    if (listener_.get() < 0)
      throw std::runtime_error("could not create loopback socket");

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    if (bind(listener_.get(), reinterpret_cast<const sockaddr *>(&address), size) != 0 ||
        getsockname(listener_.get(), reinterpret_cast<sockaddr *>(&address), &size) != 0 ||
        listen(listener_.get(), 1) != 0)
      throw std::runtime_error("could not start loopback HTTP server");

    port_ = ntohs(address.sin_port);
    request_ = received_.get_future();
    worker_ = std::thread([this, raw, wire_response = std::move(wire_response),
                          before_response = std::move(before_response)] {
      try
      {
        Serve(raw, wire_response, before_response);
      }
      catch (...)
      {
        received_.set_exception(std::current_exception());
      }
    });
  }

  ~LoopbackHttp()
  {
    shutdown(listener_.get(), SHUT_RDWR);
    worker_.join();
  }

  std::string Url(std::string_view path = {}) const
  {
    return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
  }

  std::uint16_t Port() const { return port_; }

  CapturedRequest Request()
  {
    if (request_.wait_for(std::chrono::seconds(4)) != std::future_status::ready)
      throw std::runtime_error("loopback request was not received");
    return request_.get();
  }

private:
  class Socket
  {
  public:
    explicit Socket(int fd) : fd_(fd) {}
    ~Socket()
    {
      if (fd_ >= 0)
        close(fd_);
    }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    int get() const { return fd_; }

  private:
    int fd_;
  };

  static std::size_t BodyLength(std::string_view headers)
  {
    const std::string_view prefix = "\r\nContent-Length: ";
    const auto pos = headers.find(prefix);
    if (pos == headers.npos)
      throw std::runtime_error("loopback POST missing Content-Length");

    const auto start = headers.data() + pos + prefix.size();
    std::size_t length = 0;
    const auto parsed = std::from_chars(start, headers.data() + headers.size(), length);
    if (parsed.ec != std::errc{} || length > 256 * 1024)
      throw std::runtime_error("invalid loopback POST size");
    return length;
  }

  static CapturedRequest ReadRequest(int fd)
  {
    std::array<char, 4096> buffer{};
    std::string bytes;
    auto read = [&] {
      const auto count = recv(fd, buffer.data(), buffer.size(), 0);
      if (count <= 0)
        throw std::runtime_error("could not read loopback HTTP request");
      bytes.append(buffer.data(), static_cast<std::size_t>(count));
    };
    auto boundary = bytes.find("\r\n\r\n");
    while (boundary == bytes.npos)
    {
      if (bytes.size() >= 16 * 1024)
        throw std::runtime_error("loopback HTTP request headers too large");
      read();
      boundary = bytes.find("\r\n\r\n");
    }
    const auto start = boundary + 4;
    auto headers = bytes.substr(0, start);
    const auto length = BodyLength(headers);
    while (bytes.size() - start < length)
      read();
    return {std::move(headers), bytes.substr(start, length)};
  }

  void Serve(RawResponse raw, std::string_view response, const std::function<void()> &before_response)
  {
    pollfd descriptor{listener_.get(), POLLIN, 0};
    if (poll(&descriptor, 1, 4000) <= 0)
      throw std::runtime_error("loopback HTTP client did not connect");
    const Socket peer(accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC));
    if (peer.get() < 0)
      throw std::runtime_error("loopback HTTP connection was closed");
    const timeval timeout{3, 0};
    if (setsockopt(peer.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(peer.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0)
      throw std::runtime_error("could not configure loopback request deadline");

    CapturedRequest request;
    for (std::size_t i = 0; i < raw.requests; ++i)
    {
      request = ReadRequest(peer.get());
      if (raw.drop_last_response && i + 1 == raw.requests) break;
      if (before_response)
        before_response();
      auto remaining = response;
      while (!remaining.empty())
      {
        const auto sent = send(peer.get(), remaining.data(), remaining.size(), MSG_NOSIGNAL);
        if (sent <= 0)
          break;  // The client may stop reading when it receives a terminal event.
        remaining.remove_prefix(static_cast<std::size_t>(sent));
      }
    }
    received_.set_value(std::move(request));
  }

  const Socket listener_{socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  std::uint16_t port_{};
  std::promise<CapturedRequest> received_;
  std::future<CapturedRequest> request_;
  std::thread worker_;
};
} // namespace chat::test
