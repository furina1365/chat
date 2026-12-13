#include "core/src/ChatReplay.hpp"
#include "ai/src/SseParser.hpp"
#include "support/http_response_test_peer.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string_view>
#include <vector>

namespace
{
using chat::detail::Json;
using chat::detail::ReplyWithSavedTurn;

std::vector<ai::SseEvent> ReadReplay(const HttpResponse &response)
{
  std::vector<ai::SseEvent> events;
  ai::SseParser parser([&](const ai::SseEvent &event) {
    events.push_back(event);
    return true;
  }, 128 * 1024);
  const auto wire = HttpResponseTestPeer::Output(response);
  auto position = wire.find("\r\n\r\n");
  if (position == wire.npos)
    throw std::runtime_error("missing replay HTTP header terminator");
  position += 4;
  for (;;)
  {
    const auto line = wire.find("\r\n", position);
    if (line == wire.npos)
      throw std::runtime_error("missing chunk header");
    const auto size = std::stoul(wire.substr(position, line - position), nullptr, 16);
    position = line + 2;
    if (!size)
    {
      EXPECT_EQ(wire.substr(position), "\r\n");
      return events;
    }
    EXPECT_EQ(wire.substr(position + size, 2), "\r\n");
    EXPECT_EQ(parser.Feed(std::string_view(wire).substr(position, size)), ai::SseParser::Status::Ok);
    position += size + 2;
  }
}

TEST(ChatReplay, SerializesCompletedTurnsAndPreservesContinuationMetadata)
{
  history::Turn turn;
  turn.user_message.id = 21;
  turn.user_message.created_at = history::TimePoint(std::chrono::milliseconds(1733200001000));
  turn.assistant_message.id = 22;
  turn.assistant_message.content = "saved answer";
  turn.assistant_message.reasoning = "saved thought";
  turn.assistant_message.finish_reason = "stop";
  HttpResponse response;
  HttpResponseTestPeer::SetWake(response);
  ReplyWithSavedTurn(response, 7, turn, true, false, false);
  const auto wire = HttpResponseTestPeer::Output(response);
  EXPECT_EQ(wire.find("HTTP/1.1 200 OK\r\n"), 0U);
  const auto separator = wire.find("\r\n\r\n");
  ASSERT_NE(separator, wire.npos);
  EXPECT_EQ(Json::parse(wire.substr(separator + 4)), Json({
      {"conversation_id", "7"}, {"user_message_id", "21"}, {"user_created_at", 1733200001000}, {"assistant_message_id", "22"},
      {"snapshot", true}, {"finish_reason", "stop"}, {"truncated", false},
      {"reply", "saved answer"}, {"reasoning", "saved thought"},
  }));
}

TEST(ChatReplay, RejectsUnfinishedTurnsBeforeStartingSse)
{
  for (bool credential : {false, true})
    for (auto state : {history::MessageState::Generating, history::MessageState::Interrupted, history::MessageState::Failed})
    {
      SCOPED_TRACE(::testing::Message() << credential << static_cast<int>(state));
      history::Turn turn;
      turn.assistant_message.state = state;
      HttpResponse response;
      HttpResponseTestPeer::SetWake(response);
      ReplyWithSavedTurn(response, 7, turn, false, true, credential);
      const auto wire = HttpResponseTestPeer::Output(response);
      EXPECT_EQ(wire.find("HTTP/1.1 409 Conflict\r\n"), 0U);
      const auto header = wire.find("\r\n\r\n");
      ASSERT_NE(header, wire.npos);
      const auto body = Json::parse(wire.substr(header + 4));
      if (credential && state == history::MessageState::Generating)
        EXPECT_EQ(body, Json({{"code", "chat_request_in_progress"}, {"error", "原请求仍在处理，请稍后重试。"}}));
      else
      {
        EXPECT_EQ(body.at("code"), "conflict");
        EXPECT_EQ(body.at("reason"), "request_already_recorded");
        EXPECT_FALSE(body.at("error").get<std::string>().empty());
      }
    }
}

TEST(ChatReplay, KeepsUtf8IntactAcrossChunksAndEmitsReasoningBeforeCompletion)
{
  history::Turn turn;
  turn.user_message.id = 21;
  turn.assistant_message.id = 22;
  const std::string prefix(16383, 'x');
  turn.assistant_message.content = prefix + u8"你好";
  turn.assistant_message.reasoning = "thought";
  turn.assistant_message.finish_reason = "length";
  HttpResponse response;
  HttpResponseTestPeer::SetWake(response);
  ReplyWithSavedTurn(response, 7, turn, false, true, false);
  const auto events = ReadReplay(response);
  ASSERT_EQ(events.size(), 5U);
  EXPECT_EQ(events[0].event, "meta");
  const auto meta = Json::parse(events[0].data);
  EXPECT_EQ(meta.at("assistant_message_id"), "22");
  EXPECT_FALSE(meta.contains("snapshot"));
  EXPECT_EQ(events[1].event, "delta");
  EXPECT_EQ(Json::parse(events[1].data).at("text"), prefix);
  EXPECT_EQ(events[2].event, "delta");
  EXPECT_EQ(Json::parse(events[2].data).at("text"), u8"你好");
  EXPECT_EQ(events[3].event, "reasoning_delta");
  EXPECT_EQ(Json::parse(events[3].data).at("text"), "thought");
  EXPECT_EQ(events[4].event, "done");
  EXPECT_EQ(Json::parse(events[4].data).at("finish_reason"), "length");
  EXPECT_EQ(Json::parse(events[4].data).at("truncated"), true);
}

TEST(ChatReplay, TerminatesSlowStreamsWhenContentOrReasoningFillsTheQueue)
{
  for (bool reasoning : {false, true})
  {
    SCOPED_TRACE(reasoning);
    history::Turn turn;
    turn.assistant_message.content = "small reply";
    auto &text = reasoning ? turn.assistant_message.reasoning : turn.assistant_message.content;
    text.assign(1024 * 1024, 'x');
    HttpResponse response;
    HttpResponseTestPeer::SetWake(response);
    ReplyWithSavedTurn(response, 7, turn, false, true, false);
    EXPECT_TRUE(response.overloaded());
    const auto events = ReadReplay(response);
    ASSERT_GT(events.size(), 2U);
    EXPECT_EQ(events.front().event, "meta");
    EXPECT_EQ(events.back().event, "error");
    EXPECT_EQ(Json::parse(events.back().data).at("code"), "slow_client");
  }
}
} // namespace
