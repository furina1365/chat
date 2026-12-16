#include "generation/src/Completion.hpp"
#include "core/src/ChatOutput.hpp"
#include "support/notification_test_peer.hpp"
#include "common/AssistantText.hpp"
#include "support/http_response_test_peer.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <string_view>

namespace
{
using ai::ErrorCode;
using ai::FinishReason;
using generation::detail::ApplyInterruption;
using generation::detail::ApplyModelError;
using generation::detail::ApplyModelReply;
using generation::Failure;
using generation::detail::ModelErrorEvent;
using chat::detail::ChatOutput;
using history::MessageState;
using Json = nlohmann::json;

ai::Error Error(ErrorCode code)
{
  return {code, "safe model message", std::nullopt, "upstream-request"};
}

Json ReadReply(const HttpResponse &response, std::string_view status)
{
  const auto wire = HttpResponseTestPeer::Output(response);
  EXPECT_EQ(wire.find("HTTP/1.1 " + std::string(status) + "\r\n"), 0U);
  const auto body = wire.find("\r\n\r\n");
  EXPECT_NE(body, wire.npos);
  return body == wire.npos ? Json() : Json::parse(wire.substr(body + 4));
}

Json ReadFinalEvent(const HttpResponse &response, std::string_view event)
{
  const auto wire = HttpResponseTestPeer::Output(response);
  EXPECT_EQ(wire.find("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n"), 0U);
  const auto marker = "event: " + std::string(event) + "\ndata: ";
  const auto start = wire.find(marker);
  EXPECT_NE(start, wire.npos);
  if (start == wire.npos) return {};
  const auto data = start + marker.size();
  const auto end = wire.find("\n\n", data);
  EXPECT_NE(end, wire.npos);
  if (end == wire.npos) return {};
  EXPECT_EQ(wire.substr(end), "\n\n\r\n0\r\n\r\n");
  return Json::parse(wire.substr(data, end - data));
}

TEST(ChatGenerationResult, AppendsNonStreamingAnswersToThePrefixAndKeepsStreamedDeltas)
{
  const ai::ChatResponse reply{"answer", FinishReason::Stop, "thought"};
  for (bool stream : {false, true})
  {
    SCOPED_TRACE(stream);
    history::Completion completion;
    completion.content = stream ? "prefix streamed answer" : "prefix ";
    completion.reasoning = stream ? "prefix streamed thought" : "prefix ";
    ApplyModelReply(completion, reply, stream, false, false);
    EXPECT_EQ(completion.content, stream ? "prefix streamed answer" : "prefix answer");
    EXPECT_EQ(completion.reasoning, stream ? "prefix streamed thought" : "prefix thought");
    EXPECT_EQ(completion.finish_reason, "stop");
    EXPECT_EQ(completion.state, MessageState::Completed);
    EXPECT_TRUE(completion.error.empty());
  }
}

TEST(ChatGenerationResult, AddsAMissingRefusalOnlyWhenItFits)
{
  constexpr std::string_view refusal = "模型拒绝回答此问题。";
  const ai::ChatResponse empty{" ", FinishReason::Refusal, ""};
  for (bool fits : {true, false})
  {
    SCOPED_TRACE(fits);
    history::Completion completion;
    completion.reasoning.assign(chat::kMaxAssistantTextBytes - refusal.size() - (fits ? 1 : 0), 'r');
    ApplyModelReply(completion, empty, false, false, false);
    EXPECT_EQ(completion.content, fits ? " " + std::string(refusal) : " ");
    EXPECT_EQ(completion.finish_reason, "refusal");
    EXPECT_EQ(completion.state, MessageState::Completed);
  }
  history::Completion completion;
  ApplyModelReply(completion, {"I cannot answer.", FinishReason::Refusal, ""}, false, false, false);
  EXPECT_EQ(completion.content, "I cannot answer.");
}

TEST(ChatGenerationResult, TreatsLengthWithoutMeaningfulOutputAsFailureUnlessCancelled)
{
  history::Completion empty;
  ApplyModelReply(empty, {u8" \u3000", FinishReason::Length, "only thought"}, false, false, false);
  EXPECT_EQ(empty.state, MessageState::Failed);
  EXPECT_EQ(empty.finish_reason, "length");
  EXPECT_EQ(empty.error, "模型达到生成长度上限，未生成正文。");
  EXPECT_EQ(empty.reasoning, "only thought");

  history::Completion partial;
  ApplyModelReply(partial, {"partial answer", FinishReason::Length, ""}, false, false, false);
  EXPECT_EQ(partial.state, MessageState::Completed);
  EXPECT_EQ(partial.finish_reason, "length");
  EXPECT_TRUE(partial.error.empty());

  for (bool client_cancel : {false, true})
  {
    history::Completion cancelled;
    ApplyModelReply(cancelled, {"", FinishReason::Length, ""}, false, client_cancel, !client_cancel);
    EXPECT_EQ(cancelled.state, MessageState::Interrupted);
    EXPECT_EQ(cancelled.finish_reason, "length");
    EXPECT_TRUE(cancelled.error.empty());
  }

  history::Completion other;
  ApplyModelReply(other, {"answer", FinishReason::Other, ""}, false, false, false);
  EXPECT_EQ(other.finish_reason, "other");
  EXPECT_EQ(other.state, MessageState::Completed);
}

TEST(ChatGenerationResult, ConvertsUpstreamFailuresForHttpAndSse)
{
  struct Case
  {
    ErrorCode upstream;
    const char *status;
    const char *json_code;
    const char *stream_code;
  };
  const Case cases[] = {
    {ErrorCode::Timeout, "504 Gateway Timeout", "generation_failed", "upstream_timeout"},
    {ErrorCode::ConnectTimeout, "502 Bad Gateway", "generation_failed", "upstream_connect_timeout"},
    {ErrorCode::StreamIdleTimeout, "502 Bad Gateway", "generation_failed", "upstream_idle_timeout"},
    {ErrorCode::ContextLengthExceeded, "502 Bad Gateway", "context_length_exceeded", "context_length_exceeded"},
    {ErrorCode::UnsupportedReasoningPrefix, "502 Bad Gateway", "reasoning_prefix_unsupported", "reasoning_prefix_unsupported"},
    {ErrorCode::Authentication, "502 Bad Gateway", "generation_failed", "generation_failed"},
    {ErrorCode::Upstream, "502 Bad Gateway", "generation_failed", "generation_failed"},
  };
  for (const auto &test : cases)
  {
    SCOPED_TRACE(static_cast<int>(test.upstream));
    for (bool stream : {false, true})
    {
      SCOPED_TRACE(stream);
      history::Completion completion;
      const auto error = ApplyModelError(completion, {}, Error(test.upstream), false, false);
      EXPECT_EQ(completion.state, MessageState::Failed);
      EXPECT_EQ(completion.reasoning_prefix_unsupported, test.upstream == ErrorCode::UnsupportedReasoningPrefix);

      const auto response = std::make_shared<HttpResponse>();
      HttpResponseTestPeer::SetWake(*response);
      ChatOutput output(response, stream, nullptr);
      output.Open();
      output.Finish({}, completion, error);
      const auto body = stream ? ReadFinalEvent(*response, "error") : ReadReply(*response, test.status);
      EXPECT_EQ(body, Json({{"code", stream ? test.stream_code : test.json_code}, {"error", "safe model message"}}));
    }
  }
}

TEST(ChatGenerationResult, PreservesContinuationFinishReasonOnlyWhenNoOutputChanged)
{
  history::Message assistant;
  assistant.content = "prefix";
  assistant.reasoning = "prior thought";
  assistant.finish_reason = "length";

  for (bool prefix : {false, true})
    for (bool changed_content : {false, true})
      for (bool changed_reasoning : {false, true})
      {
        SCOPED_TRACE(::testing::Message() << prefix << changed_content << changed_reasoning);
        history::Completion completion;
        completion.content = changed_content ? "prefix answer" : assistant.content;
        completion.reasoning = changed_reasoning ? "prior thought continued" : assistant.reasoning;
        ApplyModelError(completion, assistant, Error(ErrorCode::Transport), prefix, false);
        EXPECT_EQ(completion.finish_reason, prefix && !changed_content && !changed_reasoning ? "length" : "");
      }

  auto error = Error(ErrorCode::Transport);
  error.finish_reason = FinishReason::Stop;
  history::Completion completion;
  completion.content = assistant.content;
  completion.reasoning = assistant.reasoning;
  ApplyModelError(completion, assistant, error, true, false);
  EXPECT_EQ(completion.finish_reason, "stop");
}

TEST(ChatGenerationResult, RestoresThePriorFinishReasonForUnsupportedReasoningContinuation)
{
  history::Message assistant;
  assistant.finish_reason = "length";
  assistant.error = "previous error";
  history::Completion completion;
  auto error = Error(ErrorCode::UnsupportedReasoningPrefix);
  error.finish_reason = FinishReason::Stop;
  auto reply = ApplyModelError(completion, assistant, error, true, false);
  EXPECT_TRUE(completion.reasoning_prefix_unsupported);
  EXPECT_EQ(completion.finish_reason, "length");
  EXPECT_EQ(completion.error, "previous error safe model message");
  ApplyInterruption(completion, reply, true, false, false);
  EXPECT_EQ(completion.state, MessageState::Interrupted);
  EXPECT_EQ(completion.error, "生成已停止。");
  EXPECT_EQ(reply.reason, Failure::Reason::UnsupportedPrefix);
}

TEST(ChatGenerationResult, SavesCancellationAndPrefersPersistenceErrorsToModelErrors)
{
  for (bool save_failed : {false, true})
  {
    SCOPED_TRACE(save_failed);
    history::Completion completion;
    auto reply = ApplyModelError(completion, {}, Error(ErrorCode::Cancelled), false, save_failed);
    EXPECT_EQ(completion.state, MessageState::Interrupted);
    ApplyInterruption(completion, reply, false, true, save_failed);
    EXPECT_EQ(completion.state, MessageState::Interrupted);
    EXPECT_EQ(completion.error, save_failed ? "保存回复失败，请刷新历史确认。" : "客户端连接已断开，生成已中断。");
    EXPECT_EQ(reply.kind, save_failed ? Failure::Kind::Persistence : Failure::Kind::Upstream);
    EXPECT_EQ(reply.reason, Failure::Reason::Failed);
  }
  history::Completion manually_stopped;
  auto reply = ApplyModelError(manually_stopped, {}, Error(ErrorCode::Timeout), false, true);
  ApplyInterruption(manually_stopped, reply, true, true, true);
  EXPECT_EQ(manually_stopped.state, MessageState::Interrupted);
  EXPECT_EQ(manually_stopped.error, "生成已停止。");
  EXPECT_EQ(reply.kind, Failure::Kind::Persistence);
  EXPECT_EQ(reply.reason, Failure::Reason::Failed);

  history::Completion model_cancelled;
  model_cancelled.state = MessageState::Interrupted;
  ApplyInterruption(model_cancelled, reply, false, false, false);
  EXPECT_EQ(model_cancelled.error, "生成已中断。");

  history::Completion complete;
  ApplyInterruption(complete, reply, false, false, false);
  EXPECT_EQ(complete.state, MessageState::Completed);
  EXPECT_TRUE(complete.error.empty());
}

TEST(ChatGenerationResult, PublishesMetadataWithTextOnlyInTheJsonReply)
{
  history::Turn turn;
  turn.user_message.id = 21;
  turn.user_message.created_at = history::TimePoint(std::chrono::milliseconds(1733200001000));
  turn.assistant_message.id = 22;
  turn.assistant_message.conversation_id = 7;
  history::Completion completion;
  completion.content = "answer";
  completion.reasoning = "thinking";
  for (const char *finish : {"stop", "length"})
  {
    completion.finish_reason = finish;
    for (bool stream : {false, true})
    {
      SCOPED_TRACE(::testing::Message() << finish << stream);
      const auto response = std::make_shared<HttpResponse>();
      HttpResponseTestPeer::SetWake(*response);
      ChatOutput output(response, stream, nullptr);
      output.Open();
      output.Finish(turn, completion, {});
      const auto result = stream ? ReadFinalEvent(*response, "done") : ReadReply(*response, "200 OK");
      Json expected{
        {"conversation_id", "7"}, {"user_message_id", "21"}, {"assistant_message_id", "22"},
        {"user_created_at", 1733200001000},
        {"finish_reason", finish}, {"truncated", std::string_view(finish) == "length"},
      };
      if (!stream)
      {
        expected["reply"] = "answer";
        expected["reasoning"] = "thinking";
      }
      EXPECT_EQ(result, expected);
    }
  }
}

TEST(ChatGenerationResult, UsesTheInterruptionMessageWhenNoErrorWasSaved)
{
  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  history::Completion completion;
  completion.state = MessageState::Interrupted;
  ChatOutput(response, false, nullptr).Finish({}, completion, {});
  EXPECT_EQ(ReadReply(*response, "502 Bad Gateway"),
            Json({{"code", "generation_failed"}, {"error", "生成已中断。"}}));
}

TEST(ChatGenerationResult, AddsRequestMetadataOnlyWhenDeliveringAlerts)
{
  notify::Service notifications({}, "127.0.0.1", 0);
  auto critical = std::make_unique<notify::RecordingChannel>();
  auto *recording = critical.get();
  notify::ServiceTestPeer::UseChannels(notifications, std::move(critical), nullptr, nullptr);
  ChatOutput output(std::make_shared<HttpResponse>(), false, &notifications);
  output.Report(generation::detail::HistoryErrorEvent({"provider", "model", ""}, "generation_lease_lost",
                                                     "Generation lease lost before completion", nullptr, CHAT_NOTIFY_LOC));
  notify::ServiceTestPeer::ProcessPending(notifications);
  ASSERT_EQ(recording->alerts.size(), 1U);
  const auto &event = recording->alerts.front().event;
  EXPECT_EQ(event.component, "chat");
  EXPECT_EQ(event.http_method, "POST");
  EXPECT_EQ(event.http_path, "/api/chat");
}

TEST(ChatGenerationResult, ReportsHistoryFailuresWithSafeStageAndFallbackLocation)
{
  const history::GenerationModel model{"provider", "model", ""};
  const notify::SourceLocation fallback{"ChatRoutes.cc", 77, "Generate"};
  const auto event = generation::detail::HistoryErrorEvent(model, "generation_lease_lost",
                                                    "Generation lease lost before completion", nullptr, fallback);
  EXPECT_EQ(event.event_code, "generation_lease_lost");
  EXPECT_EQ(event.severity, notify::Severity::Critical);
  EXPECT_EQ(event.component, "chat");
  EXPECT_EQ(event.summary, "Generation lease lost before completion");
  EXPECT_EQ(event.provider, "provider");
  EXPECT_EQ(event.model, "model");
  EXPECT_TRUE(event.http_method.empty());
  EXPECT_TRUE(event.http_path.empty());
  EXPECT_STREQ(event.location.file, fallback.file);
  EXPECT_EQ(event.location.line, fallback.line);
  EXPECT_STREQ(event.location.function, fallback.function);
  EXPECT_TRUE(event.db_code.empty());
  EXPECT_TRUE(event.sql_state.empty());
}

TEST(ChatGenerationResult, ChoosesTheCompletionOrProgressSourceWhenBothWritesFail)
{
  const history::GenerationModel model{"provider", "model", ""};
  const notify::SourceLocation progress_call{"ChatRoutes.cc", 19, "SaveProgress"};
  const notify::SourceLocation completion_call{"ChatRoutes.cc", 42, "Finish"};
  history::Error final_error{history::ErrorCode::Unavailable, "private final error",
    {"FinalStore.cc", 61, "Commit"}, notify::ErrorOrigin::MySql, "outcome_unknown", "08007"};
  std::optional<history::Error> progress_error = history::Error{history::ErrorCode::Unavailable, "private progress error",
    {"ProgressStore.cc", 80, "Update"}, notify::ErrorOrigin::MySql, "timeout", "HYT00"};
  const auto alert = [&](notify::SourceLocation progress_location) {
    return generation::detail::CompletionSaveErrorEvent(model, final_error, progress_error, progress_location, completion_call);
  };

  const auto at_final_store = alert(progress_call);
  EXPECT_EQ(at_final_store.event_code, "reply_save_failed");
  EXPECT_EQ(at_final_store.summary, "Failed to save chat reply progress and completion");
  EXPECT_STREQ(at_final_store.location.file, "FinalStore.cc");
  EXPECT_EQ(at_final_store.location.line, 61);
  EXPECT_EQ(at_final_store.db_code, "outcome_unknown");
  EXPECT_EQ(at_final_store.sql_state, "08007");

  final_error.location = {};
  const auto at_progress_store = alert(progress_call);
  EXPECT_STREQ(at_progress_store.location.file, "ProgressStore.cc");
  EXPECT_EQ(at_progress_store.location.line, 80);
  EXPECT_EQ(at_progress_store.db_code, "timeout");
  EXPECT_EQ(at_progress_store.sql_state, "HYT00");

  progress_error->location = {};
  const auto at_progress_call = alert(progress_call);
  EXPECT_STREQ(at_progress_call.location.function, progress_call.function);
  EXPECT_EQ(at_progress_call.location.line, progress_call.line);
  EXPECT_EQ(at_progress_call.db_code, "outcome_unknown");
  EXPECT_EQ(at_progress_call.sql_state, "08007");

  const auto both_without_source = alert({});
  EXPECT_STREQ(both_without_source.location.function, completion_call.function);
  EXPECT_EQ(both_without_source.location.line, completion_call.line);
  EXPECT_EQ(both_without_source.summary, "Failed to save chat reply progress and completion");

  progress_error.reset();
  const auto only_completion = alert(progress_call);
  EXPECT_STREQ(only_completion.location.function, completion_call.function);
  EXPECT_EQ(only_completion.location.line, completion_call.line);
  EXPECT_EQ(only_completion.summary, "Failed to save final chat reply");
}

TEST(ChatGenerationResult, ProvidesSafeModelAlertsAndSkipsExpectedFailures)
{
  const history::GenerationModel model{"provider", "model", ""};
  const notify::SourceLocation fallback{"chat.cc", 77, "Generate"};
  for (auto code : {ErrorCode::Cancelled, ErrorCode::ContextLengthExceeded, ErrorCode::UnsupportedReasoningPrefix})
  {
    SCOPED_TRACE(static_cast<int>(code));
    EXPECT_FALSE(ModelErrorEvent(model, Error(code), fallback));
  }
  struct Case
  {
    ErrorCode code;
    const char *event;
    const char *summary;
  };
  const Case cases[] = {
    {ErrorCode::Timeout, "upstream_model_timeout", "Upstream model request timed out"},
    {ErrorCode::ConnectTimeout, "upstream_model_timeout", "Upstream model connection timed out"},
    {ErrorCode::StreamIdleTimeout, "upstream_model_timeout", "Upstream model stream idle timed out"},
    {ErrorCode::Authentication, "upstream_model_failed", "Upstream model authentication failed"},
    {ErrorCode::RateLimited, "upstream_model_failed", "Upstream model rate limited"},
    {ErrorCode::Transport, "upstream_model_failed", "Upstream model transport failed"},
    {ErrorCode::Upstream, "upstream_model_failed", "Upstream model returned an error"},
    {ErrorCode::InvalidResponse, "upstream_model_failed", "Upstream model returned an invalid response"},
    {ErrorCode::ResourceLimit, "upstream_model_failed", "Upstream model resource limit exceeded"},
    {ErrorCode::InvalidRequest, "upstream_model_failed", "Upstream model request was invalid"},
    {ErrorCode::UnsupportedFeature, "upstream_model_failed", "Upstream model feature is unsupported"},
    {ErrorCode::Internal, "upstream_model_failed", "Internal error during upstream model call"},
  };
  for (const auto &test : cases)
  {
    SCOPED_TRACE(static_cast<int>(test.code));
    const auto alert = ModelErrorEvent(model, Error(test.code), fallback);
    ASSERT_TRUE(alert);
    EXPECT_EQ(alert->severity, notify::Severity::Warning);
    EXPECT_EQ(alert->event_code, test.event);
    EXPECT_EQ(alert->summary, test.summary);
    EXPECT_EQ(alert->component, "ai");
    EXPECT_EQ(alert->provider, "provider");
    EXPECT_EQ(alert->model, "model");
    EXPECT_TRUE(alert->http_method.empty());
    EXPECT_TRUE(alert->http_path.empty());
    EXPECT_EQ(alert->upstream_status, 0);
    EXPECT_STREQ(alert->location.file, fallback.file);
    EXPECT_EQ(alert->location.line, 77);
    EXPECT_STREQ(alert->location.function, fallback.function);
  }
  auto upstream = Error(ErrorCode::Upstream);
  upstream.http_status = 418;
  upstream.location = {"model.cc", 21, "Call"};
  const auto alert = ModelErrorEvent(model, upstream, fallback);
  ASSERT_TRUE(alert);
  EXPECT_EQ(alert->upstream_status, 418);
  EXPECT_STREQ(alert->location.file, "model.cc");
  EXPECT_EQ(alert->location.line, 21);
  EXPECT_STREQ(alert->location.function, "Call");
}
} // namespace
