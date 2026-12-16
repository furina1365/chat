#pragma once

#include "notify/Notify.hpp"
#include "runtime/Workers.hpp"

namespace chat::detail
{
// 必须在 HTTP 服务之后创建。即使事件循环抛错，任务也会在其引用的服务析构前退出。
struct ServerShutdown
{
  runtime::Workers &model, &turnstile, &business, &attachments;
  notify::Service &notifications;

  ~ServerShutdown()
  {
    model.Stop();
    turnstile.Stop();
    business.Stop();
    attachments.Stop();
    notifications.Stop();
  }
};
} // namespace chat::detail
