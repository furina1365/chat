#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <vector>

namespace db::detail
{
template<class T> class Pool
{
public:
  using Clock = std::chrono::steady_clock;

  struct Lease
  {
    Pool *pool = nullptr;
    T *handle = nullptr;
    bool healthy = true;
    Lease(Pool *pool, T *handle) : pool(pool), handle(handle) {}
    Lease(Lease &&other) noexcept : pool(other.pool), handle(other.handle), healthy(other.healthy)
    { other.handle = nullptr; }
    Lease &operator=(Lease &&) = delete;
    ~Lease() { if (handle) pool->Release(handle, healthy); }
  };

  Pool(std::size_t limit, std::chrono::milliseconds timeout,
       std::function<T *()> create, std::function<void(T *)> destroy,
       std::chrono::milliseconds max_idle = std::chrono::milliseconds{0},
       std::chrono::milliseconds validate_after = std::chrono::milliseconds{0},
       std::function<bool(T *)> validate = {})
      : limit_(limit), timeout_(timeout), max_idle_(max_idle), validate_after_(validate_after),
        create_(std::move(create)), destroy_(std::move(destroy)), validate_(std::move(validate))
  {
    if (!limit_ || timeout_.count() <= 0 || max_idle_.count() < 0 || validate_after_.count() < 0)
      throw std::invalid_argument("Invalid connection pool configuration");
    idle_.push_back({create_(), Clock::now()});
    total_ = 1;
  }
  ~Pool() { for (const auto &entry : idle_) destroy_(entry.handle); }

  std::optional<Lease> Acquire()
  {
    const auto deadline = Clock::now() + timeout_;
    for (;;)
    {
      std::vector<T *> expired;
      std::optional<Entry> candidate;
      bool should_create = false;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!ready_.wait_until(lock, deadline, [this] { return !idle_.empty() || total_ < limit_; }))
          return std::nullopt;
        const auto now = Clock::now();
        if (max_idle_.count() > 0 && !idle_.empty())
        {
          std::vector<Entry> kept;
          kept.reserve(idle_.size());
          for (const auto &entry : idle_)
          {
            if (now - entry.last_used >= max_idle_) expired.push_back(entry.handle);
            else kept.push_back(entry);
          }
          if (!expired.empty())
          {
            total_ -= expired.size();
            idle_.swap(kept);
            ready_.notify_all();
          }
        }
        if (expired.empty())
        {
          if (!idle_.empty())
          {
            candidate = idle_.back();
            idle_.pop_back();
          }
          else if (total_ < limit_)
          {
            ++total_;
            should_create = true;
          }
        }
      }
      if (!expired.empty())
      {
        for (auto *handle : expired) destroy_(handle);
        continue;
      }
      if (candidate)
      {
        bool ok = true;
        if (validate_ && (Clock::now() - candidate->last_used >= validate_after_))
        {
          try { ok = validate_(candidate->handle); }
          catch (...) { ok = false; }
        }
        if (ok) return Lease(this, candidate->handle);
        destroy_(candidate->handle);
        std::lock_guard<std::mutex> lock(mutex_);
        --total_;
        ready_.notify_one();
        continue;
      }
      if (should_create)
      {
        try { return Lease(this, create_()); }
        catch (...)
        {
          std::lock_guard<std::mutex> lock(mutex_);
          --total_;
          ready_.notify_one();
          throw;
        }
      }
    }
  }

private:
  struct Entry
  {
    T *handle;
    Clock::time_point last_used;
  };

  void Release(T *handle, bool healthy)
  {
    if (!healthy) destroy_(handle);
    std::lock_guard<std::mutex> lock(mutex_);
    if (healthy) idle_.push_back({handle, Clock::now()});
    else --total_;
    ready_.notify_one();
  }
  std::size_t limit_, total_ = 0;
  std::chrono::milliseconds timeout_, max_idle_, validate_after_;
  std::function<T *()> create_;
  std::function<void(T *)> destroy_;
  std::function<bool(T *)> validate_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::vector<Entry> idle_;
};
} // namespace db::detail
