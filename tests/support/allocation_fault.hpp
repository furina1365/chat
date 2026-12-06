#pragma once

#include <cstddef>

namespace chat::test
{
class AllocationFault
{
public:
  explicit AllocationFault(std::size_t bytes = 0) : bytes_(bytes), previous_(active_) { active_ = this; }
  ~AllocationFault() { active_ = previous_; }
  AllocationFault(const AllocationFault &) = delete;
  AllocationFault &operator=(const AllocationFault &) = delete;

  bool Triggered() const { return triggered_; }

  static bool Consume(std::size_t bytes)
  {
    if (!active_ || active_->triggered_ || (active_->bytes_ && active_->bytes_ != bytes))
      return false;
    active_->triggered_ = true;
    return true;
  }

private:
  const std::size_t bytes_;
  AllocationFault *const previous_;
  bool triggered_ = false;
  inline static thread_local AllocationFault *active_ = nullptr;
};
} // namespace chat::test
