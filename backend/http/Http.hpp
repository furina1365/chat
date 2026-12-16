#pragma once

#include "HttpRequest.hpp"
#include "HttpResponse.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

struct HttpConfig
{
  std::string host;
  std::uint16_t port;
  int io_threads;
};

using HttpHandler = std::function<void(const HttpRequest &, const std::shared_ptr<HttpResponse> &)>;

class HttpRouter;
class EventLoop;
class TcpConnection;

namespace http::detail
{
std::unique_ptr<TcpConnection> MakeConnection(EventLoop *loop, int fd, const HttpHandler &handler,
                                              const HttpRouter *routes = nullptr);
}

// handler 在连接所属 IO 线程调用；异步任务可持有 response，跨线程返回结果。
class HttpServer
{
public:
  // routes 在服务器运行期间保持有效，供读取请求头时查找请求体限制。
  HttpServer(const HttpConfig &config, const HttpRouter &routes, HttpHandler handler);
  ~HttpServer();
  // 返回后 IO 线程已停止；销毁 server 前应取消并等待业务异步任务。
  int Run();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
