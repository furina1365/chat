#include "net/TcpServer.hpp"
#include "ServerAcceptor.hpp"
#include "common/TcpServerBase.hpp"

struct TcpServer::Impl : TcpServerBase<EventLoop, TcpConnection, net::detail::ServerAcceptor>
{
  using TcpServerBase::TcpServerBase;
};

TcpServer::TcpServer(const InetAddress &address, Factory factory)
    : impl_(std::make_unique<Impl>(address, std::move(factory))) {}
TcpServer::TcpServer(std::uint16_t port, Factory factory)
    : TcpServer(InetAddress(port), std::move(factory)) {}
TcpServer::~TcpServer() = default;
bool TcpServer::Init(int io_threads) { return impl_->Init(io_threads); }
void TcpServer::Loop() { impl_->LoopForever(); }
EventLoop &TcpServer::mainLoop() { return impl_->mainLoop(); }
std::size_t TcpServer::ioThreadCount() const { return impl_->ioThreadCount(); }
