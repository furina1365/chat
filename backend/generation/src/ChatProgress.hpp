#pragma once

#include "common/AssistantText.hpp"
#include "history/Types.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <string_view>

namespace generation::detail
{
class ProgressCheckpoint
{
public:
  using Time = std::chrono::steady_clock::time_point;
  explicit ProgressCheckpoint(Time start) : last_saved_(start) {}

  bool Due(Time now, std::size_t bytes, std::string_view delta) const
  {
    return saved_bytes_ == 0 || (!saved_meaningful_output_ && chat::HasMeaningfulText(delta)) ||
           now - last_saved_ >= std::chrono::milliseconds(250) || bytes - saved_bytes_ >= 32768;
  }

  void Saved(Time now, std::size_t bytes, std::string_view delta)
  {
    last_saved_ = now;
    saved_bytes_ = bytes;
    saved_meaningful_output_ = saved_meaningful_output_ || chat::HasMeaningfulText(delta);
  }

private:
  Time last_saved_;
  std::size_t saved_bytes_ = 0;
  bool saved_meaningful_output_ = false;
};

inline std::chrono::milliseconds LeaseRenewInterval(std::chrono::milliseconds lease)
{
  return std::clamp(lease / 3, std::chrono::milliseconds(100), std::chrono::milliseconds(60000));
}

inline std::chrono::milliseconds LeaseRetryInterval(std::chrono::milliseconds renewal)
{
  return std::clamp(renewal / 4, std::chrono::milliseconds(100), std::chrono::milliseconds(5000));
}

inline bool IsLeaseLost(history::ErrorCode code)
{
  return code == history::ErrorCode::Conflict || code == history::ErrorCode::NotFound ||
         code == history::ErrorCode::InvalidRequest;
}
} // namespace generation::detail
