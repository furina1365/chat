#include "http/HttpRouter.hpp"

void HttpRouter::Add(std::string method, std::string path, HttpHandler handler, std::size_t body_limit)
{
  routes_[{std::move(method), std::move(path)}] = {std::move(handler), body_limit};
}

const HttpRouter::Route *HttpRouter::Find(const HttpRequest &request) const
{
  const auto route = routes_.find({request.method, request.path.substr(0, request.path.find('?'))});
  return route != routes_.end() ? &route->second : nullptr;
}

std::size_t HttpRouter::BodyLimit(const HttpRequest &request) const
{
  const auto *route = Find(request);
  return route ? route->body_limit : DefaultBodyLimit;
}

void HttpRouter::SetFallback(HttpHandler handler)
{
  fallback_ = std::move(handler);
}

void HttpRouter::operator()(const HttpRequest &request, const std::shared_ptr<HttpResponse> &response) const
{
  if (const auto *route = Find(request))
    route->handler(request, response);
  else if (fallback_)
    fallback_(request, response);
  else
    response->Reply("404 Not Found", "{\"error\":\"Not Found\"}");
}
