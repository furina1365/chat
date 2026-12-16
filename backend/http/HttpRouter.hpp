#pragma once

#include "Http.hpp"
#include <map>
#include <utility>

// 启动前注册路由，启动后只读；具体处理函数由业务层提供。
class HttpRouter
{
public:
  static constexpr std::size_t DefaultBodyLimit = 256 * 1024;
  void Add(std::string method, std::string path, HttpHandler handler, std::size_t body_limit = DefaultBodyLimit);
  std::size_t BodyLimit(const HttpRequest &request) const;
  void SetFallback(HttpHandler handler);
  void operator()(const HttpRequest &request, const std::shared_ptr<HttpResponse> &response) const;

private:
  struct Route
  {
    HttpHandler handler;
    std::size_t body_limit;
  };
  const Route *Find(const HttpRequest &request) const;
  std::map<std::pair<std::string, std::string>, Route> routes_;
  HttpHandler fallback_;
};
