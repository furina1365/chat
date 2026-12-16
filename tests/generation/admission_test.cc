#include "generation/src/Admission.hpp"

#include "generation/Generation.hpp"
#include "support/generation_output.hpp"

#include <gtest/gtest.h>
#include <stdexcept>

namespace
{
using generation::detail::PendingTurn;
using generation::detail::Recovery;

TEST(GenerationAdmission, RestoresProvisionalTurnsAndUnpreparedAttachmentsBeforeCheckingCancellation)
{
  const auto unexpected_stop = [] {
    ADD_FAILURE() << "The provisional lease must survive until restoration";
    return true;
  };
  for (const auto pending : {PendingTurn{true, false, false}, PendingTurn{true, true, false},
                             PendingTurn{true, false, true}, PendingTurn{true, true, true},
                             PendingTurn{false, false, true}})
    EXPECT_EQ(pending.OnFailure(unexpected_stop), Recovery::Restore);
}

TEST(GenerationAdmission, KeepsTheQuestionAfterAnUnprotectedQueueRejectionOrDisconnect)
{
  for (const auto pending : {PendingTurn{false, false, false}, PendingTurn{false, true, false},
                             PendingTurn{false, true, true}})
  {
    EXPECT_EQ(pending.OnFailure([] { return false; }), Recovery::Fail);
    EXPECT_EQ(pending.OnFailure([] { return true; }), Recovery::Interrupt);
  }
}

using chat::test::RecordingOutput;

TEST(GenerationAdmission, ProvidesAnIndependentTokenWithoutATransport)
{
  RecordingOutput first(true), second(false);
  ASSERT_NE(first.cancellation.token, nullptr);
  ASSERT_NE(second.cancellation.token, nullptr);
  EXPECT_FALSE(first.cancellation.token->exchange(true));
  EXPECT_FALSE(second.cancellation.token->load());
}

TEST(GenerationAdmission, ReservesBeforeAuthorizingAndOnlyOpensStreamsAfterAuthorization)
{
  using generation::detail::Enqueue;
  for (bool stream : {false, true})
  {
    auto output = std::make_shared<RecordingOutput>(stream);
    const auto authorize = [&] { output->events += "authorized "; };
    const auto run = [](generation::Output &out) { out.Started({}); };
    const runtime::Submit full = [](auto, auto, const auto &) { return false; };
    EXPECT_THROW(Enqueue(full, output, authorize, run), generation::QueueFull);
    EXPECT_TRUE(output->events.empty());

    runtime::Task queued;
    const runtime::Submit reserve = [&](auto task, auto reserved, const auto &cancel) {
      EXPECT_EQ(cancel.token, output->cancellation.token);
      if (reserved) reserved();
      queued = std::move(task);
      return true;
    };
    EXPECT_THROW(Enqueue(reserve, output, [] { throw std::runtime_error("rejected"); }, run), std::runtime_error);
    EXPECT_FALSE(queued);
    EXPECT_TRUE(output->events.empty());

    Enqueue(reserve, output, authorize, run);
    EXPECT_EQ(output->events, stream ? "authorized open " : "authorized ");
    queued();
    EXPECT_EQ(output->events, stream ? "authorized open started " : "authorized started ");
  }
}

TEST(GenerationAdmission, QueuedTaskOwnsOutputAndRoutesWorkerExceptions)
{
  runtime::Task queued;
  const runtime::Submit submit = [&](auto task, auto reserved, const auto &) {
    EXPECT_FALSE(reserved);
    queued = std::move(task);
    return true;
  };
  auto output = std::make_shared<RecordingOutput>(false);
  const std::weak_ptr<RecordingOutput> observer = output;
  generation::detail::Enqueue(submit, output, {}, [](auto &) { throw std::runtime_error("failed"); });
  output.reset();
  ASSERT_FALSE(observer.expired());
  queued();
  EXPECT_EQ(observer.lock()->events, "exception ");
  queued = {};
  EXPECT_TRUE(observer.expired());
}
} // namespace
