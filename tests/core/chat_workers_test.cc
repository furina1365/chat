#include "runtime/Workers.hpp"
#include "core/src/ChatOutput.hpp"
#include "core/src/ServerShutdown.hpp"
#include "support/http_response_test_peer.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <stdexcept>
#include <system_error>

namespace runtime
{
struct WorkersTestPeer
{
  static Workers Start(const Workers::StartThread &start_thread)
  { return Workers(2, 1, true, start_thread); }

  static void CancelQueuedJob(Workers &workers)
  {
    std::lock_guard<std::mutex> lock(workers.mutex_);
    workers.jobs_.front().cancel->store(true);
  }
};
}

namespace
{
using runtime::Workers;
using runtime::WorkersTestPeer;
using namespace std::chrono_literals;

TEST(ChatWorkers, JoinsWorkersBeforeLeavingTheServerScopeOnAnException)
{
  Workers model(0, 1), turnstile(0, 1), business(1, 1), attachments(0, 1);
  notify::Service notifications({}, "127.0.0.1", 8080);
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  model.Track(cancel);
  std::promise<void> started;
  std::atomic<bool> cancelled{false};
  try
  {
    const chat::detail::ServerShutdown shutdown{model, turnstile, business, attachments, notifications};
    ASSERT_TRUE(business.Submit([&] {
      started.set_value();
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      while (!cancel->load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
      cancelled = cancel->load();
    }));
    ASSERT_EQ(started.get_future().wait_for(2s), std::future_status::ready);
    throw std::runtime_error("server loop");
  }
  catch (const std::runtime_error &)
  {
    EXPECT_TRUE(cancelled);
    for (auto *workers : {&model, &turnstile, &business, &attachments})
      EXPECT_FALSE(workers->Submit([] {}));
  }
}

TEST(ChatWorkers, JoinsAlreadyStartedWorkersIfThreadCreationFails)
{
  const auto unavailable = std::make_error_code(std::errc::resource_unavailable_try_again);
  for (int failure = 0; failure < 3; ++failure)
  {
    SCOPED_TRACE(failure);
    int attempted = 0;
    std::atomic<int> exited{0};
    try
    {
      auto workers = WorkersTestPeer::Start([&](std::function<void()> run) {
        if (attempted++ == failure)
          throw std::system_error(unavailable, "test thread creation");
        return std::thread([run = std::move(run), &exited] {
          run();
          ++exited;
        });
      });
      ADD_FAILURE() << "worker construction succeeded after a failed thread creation";
    }
    catch (const std::system_error &error)
    {
      EXPECT_EQ(error.code(), unavailable);
    }
    EXPECT_EQ(attempted, failure + 1);
    EXPECT_EQ(exited.load(), failure);
  }
}

TEST(ChatWorkers, ReservesCapacityWhileAuthorizationRuns)
{
  Workers workers(0, 1);
  std::promise<void> entered, release;
  auto authorization_ready = entered.get_future();
  auto unblock = release.get_future();
  auto submit = std::async(std::launch::async, [&] {
    return workers.Submit([] {}, [&] {
      entered.set_value();
      if (unblock.wait_for(10s) != std::future_status::ready)
        throw std::runtime_error("authorization stayed blocked");
    });
  });
  EXPECT_EQ(authorization_ready.wait_for(5s), std::future_status::ready);
  bool extra_authorized = false;
  EXPECT_FALSE(workers.Submit([] {}, [&] { extra_authorized = true; }));
  EXPECT_FALSE(extra_authorized);
  release.set_value();
  EXPECT_TRUE(submit.get());
  EXPECT_FALSE(workers.Submit([] {}));
}

TEST(ChatWorkers, ReleasesFailedReservationsAndStartsTheStreamBeforeRunningTheJob)
{
  Workers workers(1, 1);
  EXPECT_THROW(workers.Submit([] { ADD_FAILURE() << "unauthorized job executed"; }, [] {
    throw std::runtime_error("authorization failed");
  }), std::runtime_error);

  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  chat::detail::ChatOutput output(response, true, nullptr);
  std::promise<std::string> observed;
  auto result = observed.get_future();
  ASSERT_TRUE(workers.Submit([&] { observed.set_value(HttpResponseTestPeer::Output(*response)); },
                             [&] { output.Open(); }, output.cancellation));
  EXPECT_EQ(result.wait_for(5s), std::future_status::ready);
  workers.Stop();
  ASSERT_EQ(result.wait_for(0s), std::future_status::ready);
  EXPECT_EQ(result.get().find("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n"), 0U);
  EXPECT_FALSE(workers.Submit([] {}));
}

TEST(ChatWorkers, CompletesCancelledQueuedJobsWhileTheModelWorkerIsOccupied)
{
  Workers workers(1, 1, true);
  const auto response = std::make_shared<HttpResponse>();
  std::promise<void> running, release, cleaned, next;
  auto started = running.get_future();
  auto unblock = release.get_future();
  auto cancelled = cleaned.get_future();
  auto accepted = next.get_future();
  ASSERT_TRUE(workers.Submit([&] {
    running.set_value();
    EXPECT_EQ(unblock.wait_for(10s), std::future_status::ready);
  }));
  EXPECT_EQ(started.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(workers.Submit([&] {
    EXPECT_TRUE(response->cancelToken()->load());
    cleaned.set_value();
  }, {}, chat::detail::CancellationFor(response)));
  EXPECT_FALSE(workers.Submit([] {}));
  HttpResponseTestPeer::Cancel(*response);
  EXPECT_EQ(cancelled.wait_for(5s), std::future_status::ready);
  EXPECT_TRUE(workers.Submit([&] { next.set_value(); }));
  release.set_value();
  EXPECT_EQ(accepted.wait_for(5s), std::future_status::ready);
  workers.Stop();
}

TEST(ChatWorkers, MarksStreamSetupFailuresCancelledAndCancelsTrackedTokensOnShutdown)
{
  Workers workers(0, 1, true);
  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response, [] { throw std::runtime_error("could not wake the writer"); });
  chat::detail::ChatOutput output(response, true, nullptr);
  const auto tracked = std::make_shared<std::atomic<bool>>(false);
  workers.Track(std::make_shared<std::atomic<bool>>(false));
  workers.Track(tracked);
  std::promise<void> handled;
  auto result = handled.get_future();
  ASSERT_TRUE(workers.Submit([&] {
    EXPECT_TRUE(response->cancelToken()->load());
    handled.set_value();
  }, [&] { output.Open(); }, output.cancellation));
  EXPECT_EQ(result.wait_for(5s), std::future_status::ready);
  workers.Stop();
  EXPECT_TRUE(tracked->load());
}

TEST(ChatWorkers, SkipsCancelledJobsOnBothTheNormalAndDisconnectWorkers)
{
  for (bool finish_cancelled : {false, true})
  {
    SCOPED_TRACE(finish_cancelled);
    std::promise<void> entered, release, finished;
    auto started = entered.get_future();
    auto unblock = release.get_future();
    auto done = finished.get_future();
    const auto cancelled = std::make_shared<HttpResponse>();
    const auto next = std::make_shared<HttpResponse>();
    Workers workers(1, 2, finish_cancelled);
    ASSERT_TRUE(workers.Submit([&] {
      entered.set_value();
      EXPECT_EQ(unblock.wait_for(10s), std::future_status::ready);
    }));
    ASSERT_EQ(started.wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(workers.Submit([] { ADD_FAILURE() << "Cancelled work ran"; }, {}, chat::detail::CancellationFor(cancelled)));
    // Model the cancellation flag a worker can observe when shutdown races with dequeueing.
    WorkersTestPeer::CancelQueuedJob(workers);
    ASSERT_TRUE(workers.Submit([&] { finished.set_value(); }, {}, chat::detail::CancellationFor(next)));
    if (finish_cancelled)
    {
      HttpResponseTestPeer::Cancel(*cancelled);
      HttpResponseTestPeer::Cancel(*next);
      EXPECT_EQ(done.wait_for(5s), std::future_status::ready);
    }
    release.set_value();
    EXPECT_EQ(done.wait_for(5s), std::future_status::ready);
    workers.Stop();
  }
}

TEST(ChatWorkers, WaitsForAllReservedSubmissionsBeforeStopping)
{
  Workers workers(0, 3);
  const auto tracked = std::make_shared<std::atomic<bool>>(false);
  workers.Track(tracked);
  struct Authorization
  {
    std::promise<void> entered, release;
  } failed, first, last;
  std::promise<void> shutdown;
  auto stopping = shutdown.get_future();
  const auto submit = [&](Authorization &authorization, bool reject) {
    return std::async(std::launch::async, [&, reject] {
      return workers.Submit([] {}, [&] {
        authorization.entered.set_value();
        if (authorization.release.get_future().wait_for(10s) != std::future_status::ready)
          throw std::logic_error("authorization stayed blocked");
        if (reject)
          throw std::runtime_error("authorization rejected");
      });
    });
  };
  auto failed_submit = submit(failed, true);
  auto first_submit = submit(first, false);
  auto last_submit = submit(last, false);
  for (auto *authorization : {&failed, &first, &last})
    EXPECT_EQ(authorization->entered.get_future().wait_for(5s), std::future_status::ready);

  auto stopped = std::async(std::launch::async, [&] {
    shutdown.set_value();
    workers.Stop();
  });
  EXPECT_EQ(stopping.wait_for(5s), std::future_status::ready);
  EXPECT_EQ(stopped.wait_for(20ms), std::future_status::timeout);
  failed.release.set_value();
  EXPECT_THROW(failed_submit.get(), std::runtime_error);
  first.release.set_value();
  EXPECT_TRUE(first_submit.get());
  EXPECT_EQ(stopped.wait_for(20ms), std::future_status::timeout);
  EXPECT_FALSE(tracked->load());
  last.release.set_value();
  EXPECT_TRUE(last_submit.get());
  stopped.get();
  EXPECT_TRUE(tracked->load());
  EXPECT_FALSE(workers.Submit([] {}));
}
} // namespace
