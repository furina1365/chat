#pragma once

#include "http/HttpRouter.hpp"
#include <llhttp.h>
#include <string_view>

// 每个连接一个解析器；Feed 只接收新到的字节，半包状态由 llhttp 保存。
class HttpParser
{
public:
  enum class Status { NeedMore, Complete, Error };
  static constexpr std::size_t kMaxBody = HttpRouter::DefaultBodyLimit;
  static constexpr std::size_t kMaxHeader = 16384 + 4;

  explicit HttpParser(const HttpRouter *routes = nullptr);
  HttpParser(const HttpParser &) = delete;
  HttpParser &operator=(const HttpParser &) = delete;

  void Reset();
  Status Feed(std::string_view data, std::size_t &consumed);
  Status Finish();
  bool empty() const { return !has_bytes_; }
  bool shouldKeepAlive() const { return keep_alive_; }
  const HttpRequest &request() const { return request_; }
  int errorStatus() const { return error_status_; }
  const char *errorMessage() const { return error_message_; }

private:
  static int OnUrl(llhttp_t *, const char *, std::size_t);
  static int OnHeaderField(llhttp_t *, const char *, std::size_t);
  static int OnHeaderValue(llhttp_t *, const char *, std::size_t);
  static int OnHeaderComplete(llhttp_t *);
  static int OnHeadersComplete(llhttp_t *);
  static int OnBody(llhttp_t *, const char *, std::size_t);
  static int OnMessageComplete(llhttp_t *);

  int Fail(int status, const char *message);
  Status status() const;

  const HttpRouter *routes_;
  llhttp_settings_t settings_{};
  llhttp_t parser_{};
  HttpRequest request_;
  std::string header_name_, header_value_;
  std::size_t header_bytes_ = 0;
  std::size_t body_limit_ = kMaxBody;
  bool headers_done_ = false, complete_ = false, has_bytes_ = false, keep_alive_ = false;
  int error_status_ = 0;
  const char *error_message_ = "";
};
