#pragma once

#include <atomic>
#include <functional>
#include <memory>

namespace runtime
{
using Task = std::function<void()>;

// 注册时若已经取消，立即执行回调。执行阶段可以替换排队阶段的唤醒回调。
struct Cancellation
{
  std::shared_ptr<std::atomic<bool>> token;
  std::function<void(Task)> on_cancel;
};

// 无容量时不调用 on_reserved。预留后在提交线程同步调用它，成功后才允许执行 run。
using Submit = std::function<bool(Task run, Task on_reserved, const Cancellation &cancel)>;
} // namespace runtime
