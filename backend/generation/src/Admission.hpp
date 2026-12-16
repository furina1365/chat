#pragma once

#include "generation/Generation.hpp"

namespace generation::detail
{
enum class Recovery { Restore, Interrupt, Fail };

struct PendingTurn
{
  bool credential_enabled;
  bool prepared;
  bool has_attachments;

  // 撤回占位时仍需续租。保留占位时，先等续租结束再读取最新的取消标记。
  template<class StopAndCheck>
  Recovery OnFailure(StopAndCheck stop_and_check) const
  {
    if (credential_enabled || (!prepared && has_attachments))
      return Recovery::Restore;
    return stop_and_check() ? Recovery::Interrupt : Recovery::Fail;
  }
};

// 队列满和授权失败都在调用线程抛出，只有真正入队的任务持有异步输出。
template<class Generate>
void Enqueue(const runtime::Submit &submit, const std::shared_ptr<Output> &output,
             const runtime::Task &authorize, Generate generate)
{
  runtime::Task on_reserved;
  if (authorize || output->streaming)
    on_reserved = [&] {
      if (authorize) authorize();
      if (output->streaming) output->Open();
    };
  auto run = [output, generate = std::move(generate)] {
    try { generate(*output); }
    catch (...) { output->Unexpected(std::current_exception()); }
  };
  if (!submit(std::move(run), std::move(on_reserved), output->cancellation))
  {
    notify::Event event;
    event.severity = notify::Severity::Warning;
    event.event_code = "worker_queue_full";
    event.component = "chat";
    event.location = CHAT_NOTIFY_LOC;
    event.summary = "Chat request rejected because model worker queue is full";
    output->Report(std::move(event));
    throw QueueFull{};
  }
}
} // namespace generation::detail
