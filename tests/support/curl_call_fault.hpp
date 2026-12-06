#pragma once

#include <curl/curl.h>

#include <variant>

namespace chat::test
{
enum class CurlMultiCall { AddHandle, Perform, Poll, ReadCompletion };
enum class CurlUrlCall { Create, SetPath };
enum class CurlEasyCall { Create, Escape };

// The empty alternative selects curl_global_init, and a URL part selects curl_url_get.
class CurlCallFault
{
public:
  using Call = std::variant<std::monostate, CURLUPart, CurlMultiCall, CurlUrlCall, CurlEasyCall>;

  explicit CurlCallFault(Call call)
      : call_(call), previous_(active_)
  {
    active_ = this;
  }

  ~CurlCallFault() { active_ = previous_; }
  CurlCallFault(const CurlCallFault &) = delete;
  CurlCallFault &operator=(const CurlCallFault &) = delete;

  bool Triggered() const { return triggered_; }

  static bool Pending(Call call)
  {
    return active_ && !active_->triggered_ && active_->call_ == call;
  }

  static bool Consume(Call call)
  {
    if (!Pending(call))
      return false;
    active_->triggered_ = true;
    return true;
  }

private:
  const Call call_;
  CurlCallFault *const previous_;
  bool triggered_ = false;
  inline static thread_local CurlCallFault *active_ = nullptr;
};
} // namespace chat::test
