#pragma once

#include "http/HttpResponse.hpp"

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

namespace chat::detail
{
// 模型调用阻塞 worker；HTTP IO 线程只提交任务和发送结果。
class ChatWorkers
{
public:
  explicit ChatWorkers(int count, std::size_t capacity, bool finish_cancelled = false)
      : ChatWorkers(count, capacity, finish_cancelled,
                    [](auto run) { return std::thread(std::move(run)); })
  {}
  ~ChatWorkers() { Stop(); }

private:
  friend struct ChatWorkersTestPeer;
  using StartThread = std::function<std::thread(std::function<void()>)>;

  ChatWorkers(int count, std::size_t capacity, bool finish_cancelled, const StartThread &start_thread)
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
  bool Submit(std::function<void()> run, const std::function<void()> &authorize = {},
              const std::shared_ptr<HttpResponse> &response = {}, bool stream = false)
  {
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    auto response_cancel = response ? response->cancelToken() : nullptr;
    if (response)
      response->SetCancelHandler([this] {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_.notify_one();
      });
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_ || jobs_.size() + reserved_ >= capacity_)
      return false;
    std::list<Job> prepared;
    prepared.emplace_back(Job{cancel, std::move(run), response_cancel});
    tokens_.erase(std::remove_if(tokens_.begin(), tokens_.end(), [](const auto &token)
                                { return token.expired(); }), tokens_.end());
    tokens_.push_back(cancel);
    if (authorize || stream)
    {
      // 预留名额并准备好节点，解锁授权。授权成功后即承诺接收任务。
      ++reserved_;
      lock.unlock();
      try { if (authorize) authorize(); }
      catch (...)
      {
        lock.lock();
        if (--reserved_ == 0) reservations_drained_.notify_all();
        throw;
      }
      if (stream)
      {
        try { response->StartStream(); }
        catch (...) { response_cancel->store(true); }
      }
      lock.lock();
      if (--reserved_ == 0) reservations_drained_.notify_all();
    }
    jobs_.splice(jobs_.end(), prepared);
    ready_.notify_one();
    if (response_cancel && response_cancel->load())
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
    std::shared_ptr<std::atomic<bool>> response_cancel;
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
            return pending.response_cancel && pending.response_cancel->load();
          });
          return found != jobs_.end();
        });
        if (stopping_)
          return;
        job = std::move(*found);
        jobs_.erase(found);
      }
      // Generate 看到取消标记后只写入 interrupted，不请求上游。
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
} // namespace chat::detail
