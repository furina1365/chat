#pragma once

#include <curl/curl.h>

#include <optional>

namespace chat::test
{
// A URL part selects curl_url_get. An empty part selects curl_global_init.
class CurlCallFault
{
public:
  explicit CurlCallFault(std::optional<CURLUPart> part)
      : part_(part), previous_(active_)
  {
    active_ = this;
  }

  ~CurlCallFault() { active_ = previous_; }
  CurlCallFault(const CurlCallFault &) = delete;
  CurlCallFault &operator=(const CurlCallFault &) = delete;

  bool Triggered() const { return triggered_; }

  static bool Consume(std::optional<CURLUPart> part)
  {
    if (!active_ || active_->triggered_ || active_->part_ != part)
      return false;
    active_->triggered_ = true;
    return true;
  }

private:
  const std::optional<CURLUPart> part_;
  CurlCallFault *const previous_;
  bool triggered_ = false;
  inline static thread_local CurlCallFault *active_ = nullptr;
};
} // namespace chat::test
