#include "http/Http.hpp"
#include "HttpParser.hpp"
#include "net/Net.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

class HttpConnection final : public TcpConnection
{
public:
  HttpConnection(EventLoop *loop, int fd, const HttpHandler &handler, const HttpRouter *routes)
      : TcpConnection(loop, fd), loop_(loop), handler_(handler), parser_(routes)
  {
    // 大文件分段写入，最后一个短分段无需等待前一段的 ACK。
    const int enabled = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
  }
  ~HttpConnection() override { OnClose(); }

protected:
  void OnClose() override
  {
    if (response_)
    {
      response_->Cancel();
      response_->owner_ = nullptr;
      response_.reset();
    }
    StopTick();
  }
  bool HasPendingBusiness() const override { return active_; }
  void HandleBusiness() override
  {
    if (dispatched_)
    {
      Drain();
      if (dispatched_ || IsClosed() || close_after_reply_)
        return;
    }
    while (!dispatched_ && !IsClosed() && !close_after_reply_)
    {
      if (out_.overLimit())
      {
        reading_paused_ = true;
        break;
      }
      if (in_.readableBytes() == 0)
      {
        if (closing_ && !parser_.empty())
        {
          if (parser_.Finish() == HttpParser::Status::Error)
            RejectParserError();
        }
        break;
      }
      std::size_t consumed = 0;
      auto status = parser_.Feed(std::string_view(in_.peek(), in_.readableBytes()), consumed);
      in_.retrieve(consumed);
      reading_paused_ = in_.overLimit();
      if (status == HttpParser::Status::NeedMore && closing_)
        status = parser_.Finish();
      if (status == HttpParser::Status::Error)
      {
        RejectParserError();
        return;
      }
      if (status != HttpParser::Status::Complete)
        break;

      const bool peer_eof_now = closing_ && in_.readableBytes() == 0;
      const bool response_keep_alive = parser_.shouldKeepAlive() && !peer_eof_now;
      close_after_reply_ = !parser_.shouldKeepAlive();
      dispatched_ = true;
      active_ = true;
      half_close_probed_ = false;
      response_ = CreateResponse(response_keep_alive);
      dispatching_ = true;
      handler_(parser_.request(), response_);
      dispatching_ = false;
      Drain();
    }
  }

private:
  std::shared_ptr<HttpResponse> CreateResponse(bool keep_alive)
  {
    auto response = std::make_shared<HttpResponse>();
    response->owner_ = this;
    response->SetKeepAlive(keep_alive);
    std::weak_ptr<HttpResponse> weak = response;
    auto *loop = loop_;
    response->wake_ = [loop, weak]
    {
      if (auto state = weak.lock())
      {
        if (loop->IsInLoopThread() && state->owner_ && state->owner_->dispatching_)
          return;
      }
      auto resume = [weak]
      {
        auto state = weak.lock();
        if (!state)
          return;
        {
          std::lock_guard<std::mutex> lock(state->mutex_);
          state->notified_ = false;
        }
        if (state->owner_ && !state->owner_->IsClosed())
          state->owner_->ContinueHandling();
      };
      if (!loop->QueueInLoop(resume))
      {
        if (auto state = weak.lock())
          state->Cancel();
      }
    };
    return response;
  }
  void Tick()
  {
    tick_ = loop_->timerQueue().AddTimer(NowMs() + 1000, [this]
    {
      tick_ = 0;
      if (IsClosed())
        return;
      // SSE 空闲期间定期写心跳，及时发现客户端断开。
      if (active_ && response_)
      {
        dispatching_ = true;
        response_->Heartbeat();
        dispatching_ = false;
      }
      ContinueHandling();
      if (!IsClosed() && tick_ == 0 && active_ && response_ && response_->IsStreamingActive())
        Tick();
    });
  }
  void StopTick()
  {
    if (tick_)
    {
      loop_->timerQueue().Cancel(tick_);
      tick_ = 0;
    }
  }
  void Drain()
  {
    if (!response_)
      return;
    // FIN 后用一次 SSE 注释探测仍能否写入。继续读取的客户端会正常收到它。
    if (closing_ && active_ && !half_close_probed_ && !out_.readableBytes())
    {
      dispatching_ = true;
      half_close_probed_ = response_->Heartbeat(true);
      dispatching_ = false;
    }
    std::unique_lock<std::mutex> lock(response_->mutex_);
    while (!response_->output_.empty() && !out_.overLimit())
    {
      auto &text = response_->output_.front();
      auto count = std::min(text.size() - response_->offset_, out_.maxBytes() - out_.readableBytes());
      if (!out_.append(text.data() + response_->offset_, count))
      {
        lock.unlock();
        Close();
        return;
      }
      response_->offset_ += count;
      response_->queued_ -= count;
      if (response_->offset_ == text.size())
      {
        response_->output_.pop_front();
        response_->offset_ = 0;
      }
    }
    const bool empty = response_->output_.empty();
    if (empty)
      response_->notified_ = false;
    const bool streaming = response_->streaming_;
    const bool finished = response_->finished_;
    const bool overloaded = response_->overloaded_;
    lock.unlock();

    if (streaming && !finished && tick_ == 0)
      Tick();

    if (finished && empty)
    {
      StopTick();
      response_->owner_ = nullptr;
      response_.reset();
      active_ = false;
      dispatched_ = false;
      half_close_probed_ = false;
      if (close_after_reply_ || streaming || overloaded)
      {
        close_after_reply_ = true;
        closing_ = true;
      }
      else
      {
        parser_.Reset();
      }
      reading_paused_ = in_.overLimit();
      return;
    }
    reading_paused_ = !empty || in_.overLimit();
  }
  void RejectParserError()
  {
    const char *code = "400 Bad Request";
    switch (parser_.errorStatus())
    {
    case 411: code = "411 Length Required"; break;
    case 413: code = "413 Payload Too Large"; break;
    case 431: code = "431 Request Header Fields Too Large"; break;
    }
    close_after_reply_ = true;
    closing_ = true;
    dispatched_ = true;
    active_ = true;
    half_close_probed_ = false;
    response_ = CreateResponse(false);
    dispatching_ = true;
    response_->Reply(code, nlohmann::json{{"error", parser_.errorMessage()}}.dump());
    dispatching_ = false;
    Drain();
  }
  EventLoop *loop_;
  const HttpHandler &handler_;
  std::shared_ptr<HttpResponse> response_;
  TimerId tick_ = 0;
  HttpParser parser_;
  bool dispatched_ = false, active_ = false, dispatching_ = false,
       close_after_reply_ = false, half_close_probed_ = false;
};

std::unique_ptr<TcpConnection> http::detail::MakeConnection(EventLoop *loop, int fd, const HttpHandler &handler,
                                                            const HttpRouter *routes)
{
  return std::make_unique<HttpConnection>(loop, fd, handler, routes);
}

struct HttpServer::Impl
{
  int io_threads;
  HttpHandler handler;
  TcpServer server;

  Impl(const HttpConfig &config, const HttpRouter &routes, HttpHandler handler)
      : io_threads(config.io_threads), handler(std::move(handler)),
        server(InetAddress(config.port, config.host), [this, &routes](EventLoop *loop, int fd)
        {
          return http::detail::MakeConnection(loop, fd, this->handler, &routes);
        }) {}
};

HttpServer::HttpServer(const HttpConfig &config, const HttpRouter &routes, HttpHandler handler)
    : impl_(std::make_unique<Impl>(config, routes, std::move(handler))) {}
HttpServer::~HttpServer() = default;

int HttpServer::Run()
{
  PrepareServerProcess();
  if (!impl_->server.Init(impl_->io_threads))
    return 1;
  std::cout << "HTTP IO threads: " << impl_->server.ioThreadCount() << std::endl;
  impl_->server.Loop();
  return 0;
}
