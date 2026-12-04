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

  static bool Heartbeat(HttpResponse &response, bool when_empty = false)
  {
    return response.Heartbeat(when_empty);
  }

  static void Cancel(HttpResponse &response)
  {
    response.Cancel();
  }
};
