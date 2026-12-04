#pragma once

#include "http/HttpResponse.hpp"

#include <utility>

class HttpResponseTestPeer
{
public:
  static void SetWake(HttpResponse &response, std::function<void()> wake = [] {})
  {
    response.wake_ = std::move(wake);
  }

  static std::string Output(const HttpResponse &response)
  {
    std::string output;
    for (const auto &frame : response.output_)
      output += frame;
    return output;
  }

  static void Drain(HttpResponse &response)
  {
    // Simulate the connection handling its wake and consuming the full queue.
    std::lock_guard<std::mutex> lock(response.mutex_);
    response.output_.clear();
    response.queued_ = 0;
    response.offset_ = 0;
    response.notified_ = false;
  }

  static bool Heartbeat(HttpResponse &response, bool when_empty = false)
  {
    return response.Heartbeat(when_empty);
  }

  static void Cancel(HttpResponse &response)
  {
    response.Cancel();
  }
};
