#pragma once

#include "Task.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace runtime
{
// 有界工作队列。可选的取消线程及时取出排队期间被取消的任务，由任务自行收尾。
class Workers
{
public:
  explicit Workers(int count, std::size_t capacity, bool finish_cancelled = false)
      : Workers(count, capacity, finish_cancelled,
                [](auto run) { return std::thread(std::move(run)); })
  {}
  ~Workers() { Stop(); }

private:
  friend struct WorkersTestPeer;
  using StartThread = std::function<std::thread(std::function<void()>)>;

  Workers(int count, std::size_t capacity, bool finish_cancelled, const StartThread &start_thread)
      : capacity_(capacity)
  {
    threads_.reserve(static_cast<std::size_t>(std::max(0, count)) + (finish_cancelled ? 1 : 0));
    try
    {
      for (int i = 0; i < count; ++i)
        threads_.push_back(start_thread([this] { Work(); }));
      if (finish_cancelled)
        threads_.push_back(start_thread([this] { FinishCancelled(); }));
    }
    catch (...)
    {
      Stop();
      throw;
    }
  }

public:
  bool Submit(Task run, const Task &on_reserved = {}, const Cancellation &client = {})
  {
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    if (client.on_cancel)
      client.on_cancel([this] {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_.notify_one();
      });
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_ || jobs_.size() + reserved_ >= capacity_)
      return false;
    std::list<Job> prepared;
    prepared.emplace_back(Job{cancel, std::move(run), client.token});
    tokens_.erase(std::remove_if(tokens_.begin(), tokens_.end(), [](const auto &token)
                                { return token.expired(); }), tokens_.end());
    tokens_.push_back(cancel);
    if (on_reserved)
    {
      // 预留名额并准备好节点，回调在锁外执行，成功后即承诺接收任务。
      ++reserved_;
      lock.unlock();
      try { on_reserved(); }
      catch (...)
      {
        lock.lock();
        if (--reserved_ == 0) reservations_drained_.notify_all();
        throw;
      }
      lock.lock();
      if (--reserved_ == 0) reservations_drained_.notify_all();
    }
    jobs_.splice(jobs_.end(), prepared);
    ready_.notify_one();
    if (client.token && client.token->load())
      cancelled_.notify_one();
    return true;
  }

  void Track(const std::shared_ptr<std::atomic<bool>> &cancel)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    tokens_.erase(std::remove_if(tokens_.begin(), tokens_.end(), [](const auto &token) { return token.expired(); }), tokens_.end());
    tokens_.push_back(cancel);
  }

  void Stop()
  {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      stopping_ = true;
      reservations_drained_.wait(lock, [this] { return reserved_ == 0; });
      for (const auto &weak : tokens_)
        if (auto token = weak.lock())
          token->store(true);
      jobs_.clear();
    }
    ready_.notify_all();
    cancelled_.notify_one();
    for (auto &thread : threads_)
      if (thread.joinable())
        thread.join();
  }

private:
  struct Job
  {
    std::shared_ptr<std::atomic<bool>> cancel;
    std::function<void()> run;
    std::shared_ptr<std::atomic<bool>> client_cancel;
  };

  void Work()
  {
    for (;;)
    {
      Job job;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
        if (stopping_)
          return;
        job = std::move(jobs_.front());
        jobs_.pop_front();
      }
      if (!job.cancel->load())
        job.run();
    }
  }

  void FinishCancelled()
  {
    for (;;)
    {
      Job job;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        auto found = jobs_.end();
        cancelled_.wait(lock, [&] {
          if (stopping_)
            return true;
          found = std::find_if(jobs_.begin(), jobs_.end(), [](const Job &pending) {
            return pending.client_cancel && pending.client_cancel->load();
          });
          return found != jobs_.end();
        });
        if (stopping_)
          return;
        job = std::move(*found);
        jobs_.erase(found);
      }
      // 客户端取消仍执行收尾，关停取消则跳过任务。
      if (!job.cancel->load())
        job.run();
    }
  }

  std::mutex mutex_;
  std::condition_variable ready_, cancelled_, reservations_drained_;
  std::list<Job> jobs_;
  std::vector<std::weak_ptr<std::atomic<bool>>> tokens_;
  std::vector<std::thread> threads_;
  bool stopping_ = false;
  std::size_t capacity_, reserved_ = 0;
};
} // namespace runtime
