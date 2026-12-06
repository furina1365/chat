#pragma once

#include "Backend.hpp"
#if CHAT_NET_PROACTOR
#include "proactor/Acceptor.hpp"
#else
#include "reactor/Acceptor.hpp"
#endif

namespace net::detail
{
class ServerAcceptor
{
public:
  bool Init(EventLoop *loop, int fd, std::function<void(int, const InetAddress &)> callback)
  {
    return acceptor_.Init(&Access::Loop(*loop), fd, std::move(callback));
  }
  void Stop() { acceptor_.Stop(); }

private:
#if CHAT_NET_PROACTOR
  proactor::Acceptor acceptor_;
#else
  reactor::Acceptor acceptor_;
#endif
};
} // namespace net::detail
