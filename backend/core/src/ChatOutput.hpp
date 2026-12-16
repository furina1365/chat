#pragma once

#include "generation/Output.hpp"
#include "http/HttpResponse.hpp"

namespace notify { class Service; }

namespace chat::detail
{
runtime::Cancellation CancellationFor(const std::shared_ptr<HttpResponse> &response);

class ChatOutput final : public generation::Output
{
public:
  ChatOutput(std::shared_ptr<HttpResponse> response, bool stream, notify::Service *notifications);
  void Open() noexcept override;
  void Replay(const history::Turn &turn, bool continuing, bool credential_enabled) override;
  void Started(const history::Turn &turn) override;
  bool Delta(const std::string &text, bool reasoning) override;
  void Finish(const history::Turn &turn, const history::Completion &completion, generation::Failure failure) override;
  void Reject(const quota::Rejection &rejection) override;
  void HistoryError(const history::Error &error) override;
  void Unexpected(std::exception_ptr error) override;
  void Report(notify::Event event) noexcept override;

private:
  std::shared_ptr<HttpResponse> response_;
  notify::Service *notifications_;
  bool opened_ = false;
};
} // namespace chat::detail
