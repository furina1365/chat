#pragma once

#include "ChatProgress.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace generation::detail
{
class LeaseRenewer
{
public:
  struct Entry
  {
    Entry(history::GenerationRef generation, std::shared_ptr<const std::atomic<bool>> cancel, bool provisional)
        : generation(std::move(generation)), client_cancel(std::move(cancel)), provisional(provisional) {}

    bool Disconnected() const { return !provisional && client_cancel && client_cancel->load(); }

    const history::GenerationRef generation;
    std::shared_ptr<const std::atomic<bool>> client_cancel;
    std::shared_ptr<std::atomic<bool>> model_cancel = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> manual_stop{false};
    std::chrono::steady_clock::time_point next_renew{};
    bool provisional;
    bool stopped = false;
    bool renewing = false;
    std::optional<history::Error> lost_error;
  };

  class Handle
  {
  public:
    Handle(std::shared_ptr<LeaseRenewer> owner, std::shared_ptr<Entry> entry)
        : owner_(std::move(owner)), entry_(std::move(entry)) {}
    ~Handle() { Stop(); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;

    const std::shared_ptr<std::atomic<bool>> &modelCancel() const { return entry_->model_cancel; }
    void Touch() { owner_->Touch(entry_); }
    void CommitAdmission() { owner_->CommitAdmission(entry_); }
    void Stop() { owner_->StopEntry(entry_); }
    bool ManualStopRequested() const { return entry_->manual_stop.load(); }
    std::optional<history::Error> LostError() const { return owner_->LostError(entry_); }

  private:
    std::shared_ptr<LeaseRenewer> owner_;
    std::shared_ptr<Entry> entry_;
  };

  using Renew = std::function<history::Status(const history::GenerationRef &)>;

  LeaseRenewer(std::chrono::milliseconds lease, Renew renew)
      : renew_(std::move(renew)),
        renew_interval_(LeaseRenewInterval(lease)),
        retry_interval_(LeaseRetryInterval(renew_interval_))
  {}

  ~LeaseRenewer()
  {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      entries_.clear();
    }
    cv_.notify_all();
    if (thread_.joinable())
      thread_.join();
  }

  static std::shared_ptr<Handle> Track(const std::shared_ptr<LeaseRenewer> &self,
                                       const history::GenerationRef &generation,
                                       std::shared_ptr<const std::atomic<bool>> client_cancel, bool provisional)
  {
    auto entry = std::make_shared<Entry>(generation, std::move(client_cancel), provisional);
    entry->next_renew = std::chrono::steady_clock::now() + self->renew_interval_;
    {
      std::lock_guard<std::mutex> lock(self->mutex_);
      if (!self->stopping_)
      {
        if (!self->thread_.joinable())
          self->thread_ = std::thread([raw = self.get()] { raw->Run(); });
        self->entries_.push_back(entry);
      }
    }
    self->cv_.notify_one();
    return std::make_shared<Handle>(self, std::move(entry));
  }

  bool RequestStop(history::UserId user, history::ConversationId conversation, const std::string &request_id)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &entry : entries_)
    {
      const auto &generation = entry->generation;
      if (!entry->stopped && generation.user_id == user && generation.conversation_id == conversation &&
          generation.generation_id == request_id)
      {
        entry->manual_stop.store(true);
        entry->model_cancel->store(true);
        return true;
      }
    }
    return false;
  }

  void Touch(const std::shared_ptr<Entry> &entry)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!entry->stopped)
      entry->next_renew = std::chrono::steady_clock::now() + renew_interval_;
  }

  void CommitAdmission(const std::shared_ptr<Entry> &entry)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    entry->provisional = false;
    cv_.notify_one();
  }

  void StopEntry(const std::shared_ptr<Entry> &entry)
  {
    std::unique_lock<std::mutex> lock(mutex_);
    entry->stopped = true;
    entries_.erase(std::remove(entries_.begin(), entries_.end(), entry), entries_.end());
    done_cv_.wait(lock, [&] { return !entry->renewing; });
  }

  std::optional<history::Error> LostError(const std::shared_ptr<Entry> &entry) const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return entry->lost_error;
  }

private:
  void Run()
  {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;)
    {
      if (stopping_)
        return;
      if (entries_.empty())
      {
        cv_.wait(lock, [this] { return stopping_ || !entries_.empty(); });
        continue;
      }
      auto now = std::chrono::steady_clock::now();
      std::shared_ptr<Entry> earliest;
      for (auto it = entries_.begin(); it != entries_.end();)
      {
        auto &entry = *it;
        if (entry->stopped || entry->Disconnected())
        {
          entry->stopped = true;
          it = entries_.erase(it);
          continue;
        }
        if (!earliest || entry->next_renew < earliest->next_renew)
          earliest = entry;
        ++it;
      }
      if (!earliest)
        continue;
      if (earliest->next_renew > now)
      {
        cv_.wait_until(lock, earliest->next_renew);
        continue;
      }
      auto due = std::move(earliest);
      due->renewing = true;
      lock.unlock();

      auto status = renew_(due->generation);

      lock.lock();
      due->renewing = false;
      done_cv_.notify_all();
      if (stopping_ || due->stopped || due->Disconnected())
      {
        due->stopped = true;
        entries_.erase(std::remove(entries_.begin(), entries_.end(), due), entries_.end());
        continue;
      }
      if (auto *error = std::get_if<history::Error>(&status))
      {
        if (IsLeaseLost(error->code))
        {
          due->lost_error = *error;
          due->model_cancel->store(true);
          due->stopped = true;
          entries_.erase(std::remove(entries_.begin(), entries_.end(), due), entries_.end());
        }
        else
        {
          due->next_renew = std::chrono::steady_clock::now() + retry_interval_;
        }
      }
      else
      {
        due->next_renew = std::chrono::steady_clock::now() + renew_interval_;
      }
    }
  }

  Renew renew_;
  std::chrono::milliseconds renew_interval_;
  std::chrono::milliseconds retry_interval_;
  mutable std::mutex mutex_;
  std::condition_variable cv_, done_cv_;
  std::vector<std::shared_ptr<Entry>> entries_;
  std::thread thread_;
  bool stopping_ = false;
};
} // namespace generation::detail
