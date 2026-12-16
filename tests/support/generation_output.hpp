#pragma once

#include "generation/Output.hpp"

#include <gtest/gtest.h>

namespace chat::test
{
struct RecordingOutput : generation::Output
{
  explicit RecordingOutput(bool stream) : Output(stream, {}) {}

  std::string events, content, reasoning;
  history::MessageId assistant_id = 0;
  history::Completion completion;

  void Open() noexcept override { events += "open "; }
  void Started(const history::Turn &turn) override
  {
    events += "started ";
    assistant_id = turn.assistant_message.id;
  }
  bool Delta(const std::string &text, bool thought) override
  {
    events += thought ? "reasoning " : "delta ";
    (thought ? reasoning : content) += text;
    return true;
  }
  void Finish(const history::Turn &turn, const history::Completion &result, generation::Failure) override
  {
    events += "finished ";
    EXPECT_EQ(turn.assistant_message.id, assistant_id);
    completion = result;
  }
  void Replay(const history::Turn &turn, bool, bool) override
  {
    events += "replay ";
    assistant_id = turn.assistant_message.id;
    content = turn.assistant_message.content;
  }
  void Unexpected(std::exception_ptr) override { events += "exception "; }
  void Reject(const quota::Rejection &) override { ADD_FAILURE(); }
  void HistoryError(const history::Error &error) override { ADD_FAILURE() << error.message; }
};
} // namespace chat::test
