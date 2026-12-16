#pragma once

#include "history/Types.hpp"
#include "notify/Types.hpp"
#include "quota/Admission.hpp"
#include "runtime/Task.hpp"

#include <exception>
#include <utility>

namespace generation
{
struct Failure
{
  enum class Kind { Upstream, Timeout, Persistence };
  enum class Reason { Failed, Timeout, ConnectTimeout, IdleTimeout, ContextLength, UnsupportedPrefix };
  Kind kind = Kind::Upstream;
  Reason reason = Reason::Failed;
};

// 拒绝和回放可能在 Start 内完成。新生成由任务持有输出，直到最后一次写入结束。
class Output
{
public:
  Output(bool stream, runtime::Cancellation cancel)
      : streaming(stream),
        cancellation{cancel.token ? std::move(cancel.token) : std::make_shared<std::atomic<bool>>(false),
                     std::move(cancel.on_cancel)}
  {}
  virtual ~Output() = default;

  const bool streaming;
  const runtime::Cancellation cancellation;
  // 授权后已经承诺接收任务，打开输出失败只能标记取消。
  virtual void Open() noexcept = 0;
  virtual void Replay(const history::Turn &turn, bool continuing, bool credential_enabled) = 0;
  virtual void Started(const history::Turn &turn) = 0;
  virtual bool Delta(const std::string &text, bool reasoning) = 0;
  virtual void Finish(const history::Turn &turn, const history::Completion &completion, Failure failure) = 0;
  virtual void Reject(const quota::Rejection &rejection) = 0;
  virtual void HistoryError(const history::Error &error) = 0;
  virtual void Unexpected(std::exception_ptr error) = 0;
  // 诊断事件与用户可见结果分开传递。调用方负责补充请求来源。
  virtual void Report(notify::Event) noexcept {}
};
} // namespace generation
