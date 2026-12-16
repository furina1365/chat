#include "generation/src/LeaseRenewer.hpp"

#include <gtest/gtest.h>

#include <future>

namespace
{
using generation::detail::LeaseRenewer;
using history::Error;
using history::ErrorCode;
using history::GenerationRef;
using history::Status;
using namespace std::chrono_literals;

constexpr auto wait_limit = 4s;
const GenerationRef first{1, 2, 3, "first-revision"};
const GenerationRef second{1, 2, 4, "second-revision"};

TEST(LeaseRenewer, RetriesTemporaryErrorsAndCancelsTheModelWhenTheLeaseIsLost)
{
  std::atomic<int> calls{0};
  auto renewer = std::make_shared<LeaseRenewer>(300ms, [&](const GenerationRef &generation) -> Status {
    EXPECT_EQ(generation.message_id, first.message_id);
    if (calls.fetch_add(1) == 0)
      return Error{ErrorCode::Unavailable, "temporary failure"};
    return Error{ErrorCode::Conflict, "lost the lease"};
  });
  auto client_cancel = std::make_shared<std::atomic<bool>>(false);
  auto handle = LeaseRenewer::Track(renewer, first, client_cancel, false);

  const auto deadline = std::chrono::steady_clock::now() + wait_limit;
  auto lost = handle->LostError();
  while (!lost && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(5ms);
    lost = handle->LostError();
  }
  ASSERT_TRUE(lost);
  EXPECT_EQ(lost->code, ErrorCode::Conflict);
  EXPECT_EQ(lost->message, "lost the lease");
  EXPECT_EQ(calls.load(), 2);
  EXPECT_TRUE(handle->modelCancel()->load());
  EXPECT_FALSE(client_cancel->load());
  EXPECT_FALSE(handle->ManualStopRequested());
  EXPECT_FALSE(renewer->RequestStop(first.user_id, first.conversation_id, first.generation_id));
}

TEST(LeaseRenewer, ContinuesRenewingDisconnectedProvisionalWorkUntilAdmissionCompletes)
{
  std::promise<void> provisional_renewing, finish_renewing, active_renewed;
  auto provisional = provisional_renewing.get_future();
  auto release = finish_renewing.get_future();
  auto active = active_renewed.get_future();
  std::atomic<int> provisional_calls{0};
  std::atomic<int> active_calls{0};
  auto renewer = std::make_shared<LeaseRenewer>(300ms, [&](const GenerationRef &generation) -> Status {
    if (generation.message_id == first.message_id)
    {
      if (provisional_calls.fetch_add(1) == 0)
      {
        provisional_renewing.set_value();
        EXPECT_EQ(release.wait_for(wait_limit), std::future_status::ready);
      }
    }
    else if (active_calls.fetch_add(1) == 0)
      active_renewed.set_value();
    return std::monostate{};
  });
  auto disconnected = std::make_shared<std::atomic<bool>>(true);
  auto handle = LeaseRenewer::Track(renewer, first, disconnected, true);

  const auto started = provisional.wait_for(wait_limit);
  EXPECT_EQ(started, std::future_status::ready);
  handle->CommitAdmission();
  finish_renewing.set_value();
  auto live = LeaseRenewer::Track(renewer, second, {}, false);
  EXPECT_EQ(active.wait_for(wait_limit), std::future_status::ready);
  EXPECT_EQ(provisional_calls.load(), 1);
  EXPECT_FALSE(handle->LostError());
  EXPECT_FALSE(renewer->RequestStop(first.user_id, first.conversation_id, first.generation_id));
}

TEST(LeaseRenewer, StopsOnlyMatchingGenerationsAndWaitsForAnInFlightRenewal)
{
  std::promise<void> started, release, stop_entered;
  auto in_flight = started.get_future();
  auto unblock = release.get_future();
  auto stopping = stop_entered.get_future();
  std::atomic<int> calls{0};
  auto renewer = std::make_shared<LeaseRenewer>(300ms, [&](const GenerationRef &) -> Status {
    if (calls.fetch_add(1) == 0)
    {
      started.set_value();
      EXPECT_EQ(unblock.wait_for(wait_limit), std::future_status::ready);
    }
    return Error{ErrorCode::Conflict, "completion raced with local stop"};
  });
  auto handle = LeaseRenewer::Track(renewer, first, {}, false);
  EXPECT_EQ(in_flight.wait_for(wait_limit), std::future_status::ready);
  EXPECT_FALSE(renewer->RequestStop(99, first.conversation_id, first.generation_id));
  EXPECT_FALSE(renewer->RequestStop(first.user_id, 99, first.generation_id));
  EXPECT_FALSE(renewer->RequestStop(first.user_id, first.conversation_id, "other-revision"));
  EXPECT_TRUE(renewer->RequestStop(first.user_id, first.conversation_id, first.generation_id));
  EXPECT_TRUE(handle->ManualStopRequested());
  EXPECT_TRUE(handle->modelCancel()->load());

  auto finished = std::async(std::launch::async, [&] {
    stop_entered.set_value();
    handle->Stop();
  });
  EXPECT_EQ(stopping.wait_for(wait_limit), std::future_status::ready);
  const auto deadline = std::chrono::steady_clock::now() + wait_limit;
  bool still_tracked = true;
  while (still_tracked && std::chrono::steady_clock::now() < deadline)
  {
    still_tracked = renewer->RequestStop(first.user_id, first.conversation_id, first.generation_id);
    if (still_tracked) std::this_thread::sleep_for(5ms);
  }
  EXPECT_FALSE(still_tracked);
  EXPECT_EQ(finished.wait_for(0ms), std::future_status::timeout);
  release.set_value();
  EXPECT_EQ(finished.wait_for(wait_limit), std::future_status::ready);
  finished.get();
  handle->Touch();
  EXPECT_FALSE(handle->LostError());
  EXPECT_EQ(calls.load(), 1);
}

TEST(LeaseRenewer, DefersTouchedLeasesUntilEarlierScheduledWorkHasRenewed)
{
  const GenerationRef third{1, 2, 5, "third-revision"};
  std::promise<void> blocker_started, release_blocker;
  std::promise<std::vector<history::MessageId>> observed_order;
  auto started = blocker_started.get_future();
  auto unblock = release_blocker.get_future();
  auto order = observed_order.get_future();
  std::vector<history::MessageId> renewed;
  auto renewer = std::make_shared<LeaseRenewer>(300ms, [&](const auto &generation) -> Status {
    if (generation.message_id == first.message_id)
    {
      blocker_started.set_value();
      EXPECT_EQ(unblock.wait_for(wait_limit), std::future_status::ready);
    }
    else
    {
      renewed.push_back(generation.message_id);
      if (renewed.size() == 2) observed_order.set_value(renewed);
    }
    return Error{ErrorCode::Conflict, "generation finished during renewal"};
  });
  const auto blocker = LeaseRenewer::Track(renewer, first, {}, false);
  EXPECT_EQ(started.wait_for(wait_limit), std::future_status::ready);
  const auto deferred = LeaseRenewer::Track(renewer, second, {}, false);
  const auto earlier = LeaseRenewer::Track(renewer, third, {}, false);
  std::this_thread::sleep_for(5ms);
  deferred->Touch();
  release_blocker.set_value();

  ASSERT_EQ(order.wait_for(wait_limit), std::future_status::ready);
  EXPECT_EQ(order.get(), (std::vector<history::MessageId>{third.message_id, second.message_id}));
}

TEST(LeaseRenewer, RemovesDisconnectedCommittedWorkWithoutCallingStorage)
{
  std::promise<history::MessageId> renewed;
  auto done = renewed.get_future();
  std::atomic<int> calls{0};
  auto renewer = std::make_shared<LeaseRenewer>(300ms, [&](const auto &generation) -> Status {
    if (calls.fetch_add(1) == 0) renewed.set_value(generation.message_id);
    return Error{ErrorCode::Conflict, "generation finished during renewal"};
  });
  const auto disconnected = std::make_shared<std::atomic<bool>>(true);
  const auto removed = LeaseRenewer::Track(renewer, first, disconnected, false);
  const auto active = LeaseRenewer::Track(renewer, second, {}, false);

  ASSERT_EQ(done.wait_for(wait_limit), std::future_status::ready);
  EXPECT_EQ(done.get(), second.message_id);
  EXPECT_EQ(calls.load(), 1);
  EXPECT_FALSE(removed->LostError());
  EXPECT_FALSE(renewer->RequestStop(first.user_id, first.conversation_id, first.generation_id));
}

TEST(LeaseRenewer, AcceptsNewWorkAfterRemovingTheOnlyDisconnectedGeneration)
{
  std::promise<history::MessageId> renewed;
  auto done = renewed.get_future();
  std::atomic<int> calls{0};
  auto renewer = std::make_shared<LeaseRenewer>(300ms, [&](const auto &generation) -> Status {
    if (calls.fetch_add(1) == 0) renewed.set_value(generation.message_id);
    return Error{ErrorCode::Conflict, "generation finished during renewal"};
  });
  const auto disconnected = std::make_shared<std::atomic<bool>>(true);
  const auto removed = LeaseRenewer::Track(renewer, first, disconnected, false);
  const auto deadline = std::chrono::steady_clock::now() + wait_limit;
  bool still_tracked = true;
  while (still_tracked && std::chrono::steady_clock::now() < deadline)
  {
    still_tracked = renewer->RequestStop(first.user_id, first.conversation_id, first.generation_id);
    if (still_tracked) std::this_thread::sleep_for(5ms);
  }
  ASSERT_FALSE(still_tracked);
  EXPECT_EQ(calls.load(), 0);
  EXPECT_FALSE(removed->LostError());

  const auto active = LeaseRenewer::Track(renewer, second, {}, false);
  ASSERT_EQ(done.wait_for(wait_limit), std::future_status::ready);
  EXPECT_EQ(done.get(), second.message_id);
  EXPECT_EQ(calls.load(), 1);
}
} // namespace
