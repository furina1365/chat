#pragma once

#include "common/Curl.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace chat::test
{
struct Response
{
  long status = 0;
  std::string headers;
  std::string body;

  nlohmann::json Json() const { return nlohmann::json::parse(body); }

  std::string Header(const std::string &name) const
  {
    auto start = headers.find("\r\n" + name + ": ");
    if (start == headers.npos)
      return {};
    start += name.size() + 4;
    return headers.substr(start, headers.find("\r\n", start) - start);
  }
};

inline Response RequestUrl(const std::string &method, const std::string &url,
                           const std::optional<std::string> &body = std::nullopt,
                           const std::vector<std::string> &headers = {}, long timeout_ms = 5000L)
{
  transport::InitCurl();
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
  if (!curl)
    throw std::runtime_error("Could not initialize the HTTP test client");

  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> fields(nullptr, curl_slist_free_all);
  for (const auto &header : headers)
  {
    auto *list = curl_slist_append(fields.get(), header.c_str());
    if (!list)
      throw std::bad_alloc();
    fields.release();
    fields.reset(list);
  }

  Response response;
  auto append = +[](char *data, std::size_t size, std::size_t count, void *target) -> std::size_t {
    static_cast<std::string *>(target)->append(data, size * count);
    return size * count;
  };
  curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_NOPROXY, "*");
  curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, timeout_ms);
  curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, method.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, fields.get());
  curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, append);
  curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &response.headers);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, append);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response.body);
  if (body)
  {
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(body->size()));
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body->data());
  }
  const auto result = curl_easy_perform(curl.get());
  if (result != CURLE_OK)
    throw std::runtime_error("HTTP test request " + url + " failed: " + curl_easy_strerror(result));
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &response.status);
  return response;
}

inline Response Request(const std::string &method, const std::string &path,
                        const std::optional<std::string> &body = std::nullopt,
                        const std::vector<std::string> &headers = {},
                        std::optional<std::uint16_t> port = std::nullopt)
{
  const char *default_port = std::getenv("CHAT_TEST_PORT");
  if (!port && !default_port)
    throw std::runtime_error("CHAT_TEST_PORT is required for HTTP integration");
  const auto url = std::string("http://127.0.0.1:") +
                   (port ? std::to_string(*port) : std::string(default_port)) + path;
  return RequestUrl(method, url, body, headers);
}

class Session
{
public:
  Session() = default;
  explicit Session(std::uint16_t port) : port_(port) {}

  Response Get(const std::string &path) const
  { return Request("GET", path, std::nullopt, Headers(), port_); }

  Response Post(const std::string &path, const nlohmann::json &body) const
  {
    auto fields = Headers();
    fields.emplace_back("Content-Type: application/json");
    fields.emplace_back("X-Chat-Request: 1");
    return Request("POST", path, body.dump(), fields, port_);
  }

  void SaveCookie(const Response &response)
  {
    const auto cookie = response.Header("Set-Cookie");
    cookie_ = cookie.substr(0, cookie.find(';'));
  }

private:
  std::vector<std::string> Headers() const
  {
    if (cookie_.empty())
      return {};
    return {"Cookie: " + cookie_};
  }

  std::string cookie_;
  std::optional<std::uint16_t> port_;
};
} // namespace chat::test
