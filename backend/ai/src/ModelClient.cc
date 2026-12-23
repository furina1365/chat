#include "ai/ModelClient.hpp"
#include "SseParser.hpp"
#include "ModelResponseState.hpp"
#include "ModelHttpError.hpp"
#include "common/AssistantText.hpp"
#include "common/Curl.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace ai
{
  namespace
  {
    using Json = nlohmann::json;
    using Clock = std::chrono::steady_clock;
    void InitCurl() { transport::InitCurl(); }
    struct ModelCapabilities
    {
      bool reasoning_effort = false;
      bool body_prefix = false;
      bool reasoning_prefix = false;
    };

    ModelCapabilities Capabilities(const ModelConfig &config)
    {
      if (config.api != Api::OpenAICompletions || config.provider != "deepseek")
        return {};

      static constexpr std::pair<std::string_view, ModelCapabilities> known_models[] = {
        {"deepseek-flash", {true, true, true}},
        {"deepseek-v4-flash", {true, true, true}},
        {"deepseek-v4-flash-vision-exp", {true, true, true}},
        {"deepseek-v4-pro", {true, true, false}},
      };
      for (const auto &[model, capabilities] : known_models)
        if (config.model == model) return capabilities;
      return {};
    }

    std::string PrefixUrl(const std::string &base, const char *endpoint)
    {
      auto url = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>(curl_url(), curl_url_cleanup);
      char *part = nullptr;
      if (!url || curl_url_set(url.get(), CURLUPART_URL, base.c_str(), 0) != CURLUE_OK ||
          curl_url_get(url.get(), CURLUPART_PATH, &part, 0) != CURLUE_OK)
        throw std::invalid_argument("模型地址无效");
      const auto base_path = std::unique_ptr<char, decltype(&curl_free)>(part, curl_free);
      std::string path(base_path.get());
      if (path == "/") path.clear();
      if (path.size() >= 3 && path.compare(path.size() - 3, 3, "/v1") == 0)
        path.resize(path.size() - 3);
      if (path.size() < 5 || path.compare(path.size() - 5, 5, "/beta") != 0)
        path += "/beta";
      path += endpoint;
      if (curl_url_set(url.get(), CURLUPART_PATH, path.c_str(), 0) != CURLUE_OK ||
          curl_url_get(url.get(), CURLUPART_URL, &part, 0) != CURLUE_OK)
        throw std::invalid_argument("模型地址无效");
      return std::unique_ptr<char, decltype(&curl_free)>(part, curl_free).get();
    }

    struct Transfer : ModelResponseState
    {
      const ModelConfig &config;
      const CancelToken &cancel;
      long http_status = 0;
      std::string content_type, body;
      std::size_t received = 0;
      std::unique_ptr<SseParser> parser;
      std::optional<Clock::time_point> idle_deadline;
      bool idle_timed_out = false;
      bool upstream_called = false;
      bool request_started = false;

      Transfer(const ModelConfig &settings, const CancelToken &token, const TextSink *callback,
               const TextSink *reasoning_callback, std::size_t text_budget)
          : ModelResponseState(text_budget, callback, reasoning_callback),
            config(settings), cancel(token) {}
    };

    size_t Header(char *data, size_t size, size_t count, void *context) noexcept
    {
      auto &transfer = *static_cast<Transfer *>(context);
      size_t length = size * count;
      try
      {
        std::string line(data, length);
        if (line.rfind("HTTP/", 0) == 0)
        {
          auto space = line.find(' ');
          transfer.http_status = std::stol(line.substr(space + 1, 3));
          transfer.content_type.clear();
        }
        else
        {
          std::transform(line.begin(), line.end(), line.begin(), [](unsigned char c)
                         { return std::tolower(c); });
          if (line.rfind("content-type:", 0) == 0)
            transfer.content_type = line.substr(13);
        }
        return length;
      }
      catch (...)
      {
        return 0;
      }
    }
    size_t Write(char *data, size_t size, size_t count, void *context) noexcept
    {
      auto &t = *static_cast<Transfer *>(context);
      size_t length = size * count;
      try
      {
        if (t.cancel.Requested())
        {
          t.failure = Failure(ErrorCode::Cancelled, "生成已停止。", CHAT_NOTIFY_LOC);
          return 0;
        }
        if (t.terminal) return 0;
        if (t.sink && t.config.stream_idle_timeout && length)
          t.idle_deadline = Clock::now() + *t.config.stream_idle_timeout;
        const bool success = t.http_status >= 200 && t.http_status < 300;
        const bool stream = success && t.sink;
        const auto limit = stream ? t.config.max_stream_bytes : t.config.max_response_bytes;
        const auto accepted = std::min(length, limit - t.received);
        t.received += accepted;
        if (!stream)
        {
          if (accepted != length)
          {
            t.failure = Failure(ErrorCode::ResourceLimit, "模型响应超过大小限制。", CHAT_NOTIFY_LOC);
            return 0;
          }
          if (success) t.body.append(data, length);
          else
          {
            constexpr std::size_t max_error_bytes = 16 * 1024;
            t.body.append(data, std::min(length, max_error_bytes - t.body.size()));
          }
          return length;
        }
        if (t.content_type.find("text/event-stream") == std::string::npos)
        {
          t.failure = Failure(ErrorCode::InvalidResponse, "模型未返回 SSE 流。", CHAT_NOTIFY_LOC);
          return 0;
        }
        // 同一次写入回调可能同时包含合规的完整事件和超限数据。
        auto status = t.parser->Feed(std::string_view(data, accepted));
        if (status == SseParser::Status::LimitExceeded)
          t.failure = Failure(ErrorCode::ResourceLimit, "模型 SSE 事件超过大小限制。", CHAT_NOTIFY_LOC);
        if (status == SseParser::Status::CallbackError && !t.failure)
          t.failure = Failure(ErrorCode::Internal, "处理模型事件失败。", CHAT_NOTIFY_LOC);
        if (status == SseParser::Status::Ok && accepted != length)
        {
          t.failure = Failure(ErrorCode::ResourceLimit, "模型 SSE 流超过大小限制。", CHAT_NOTIFY_LOC);
          return 0;
        }
        // 正常终止事件也会让解析器停止。接收这次回调，让 libcurl 有机会
        // 同时读完 HTTP 分帧，否则写回调报错会丢弃可复用的连接。
        if (status == SseParser::Status::Stopped && t.terminal && !t.failure)
          return length;
        return status == SseParser::Status::Ok ? length : 0;
      }
      catch (...)
      {
        t.failure = Failure(ErrorCode::Internal, "接收模型响应失败。", CHAT_NOTIFY_LOC);
        return 0;
      }
    }
    int BeforeRequest(void *context, char *, char *, int, int) noexcept
    {
      // 复用连接在返回响应头之前断开时，libcurl 可能自动重发 POST。
      // 上游可能已经开始计费，不能把同一次生成再提交一次。
      auto &t = *static_cast<Transfer *>(context);
      return std::exchange(t.request_started, true) ? CURL_PREREQFUNC_ABORT : CURL_PREREQFUNC_OK;
    }

    int Progress(void *context, curl_off_t, curl_off_t, curl_off_t, curl_off_t uploaded) noexcept
    {
      auto &t = *static_cast<Transfer *>(context);
      if (uploaded > 0) t.upstream_called = true;
      return t.cancel.Requested() ? 1 : 0;
    }

    bool TransferStarted(CURL *curl)
    {
      curl_off_t pretransfer = 0;
      curl_easy_getinfo(curl, CURLINFO_PRETRANSFER_TIME_T, &pretransfer);
      return pretransfer > 0;
    }

    CURLcode Perform(CURLM *multi, CURL *curl, Transfer &transfer)
    {
      if (!multi || curl_multi_add_handle(multi, curl) != CURLM_OK)
        return CURLE_FAILED_INIT;

      constexpr std::chrono::milliseconds cancel_poll{50};
      CURLcode result = CURLE_RECV_ERROR;
      for (;;)
      {
        if (transfer.cancel.Requested())
        {
          result = CURLE_ABORTED_BY_CALLBACK;
          break;
        }
        int running = 0;
        if (curl_multi_perform(multi, &running) != CURLM_OK)
          break;
        if (!running)
        {
          int pending = 0;
          auto *message = curl_multi_info_read(multi, &pending);
          if (message && message->msg == CURLMSG_DONE && message->easy_handle == curl)
            result = message->data.result;
          break;
        }
        // 上游可能只发 SSE 终止事件而不结束 HTTP 响应。不要为复用连接继续等待。
        if (transfer.terminal) break;
        auto poll = cancel_poll;
        if (transfer.sink && transfer.config.stream_idle_timeout)
        {
          auto now = Clock::now();
          // DNS、连接与协议握手完成后开始等待响应体。
          if (!transfer.idle_deadline && TransferStarted(curl))
            transfer.idle_deadline = now + *transfer.config.stream_idle_timeout;
          if (transfer.idle_deadline)
          {
            auto remaining = *transfer.idle_deadline - now;
            if (remaining <= Clock::duration::zero())
            {
              transfer.idle_timed_out = true;
              result = CURLE_OPERATION_TIMEDOUT;
              break;
            }
            poll = std::min(poll, std::chrono::ceil<std::chrono::milliseconds>(remaining));
          }
        }
        if (curl_multi_poll(multi, nullptr, 0, static_cast<int>(poll.count()), nullptr) != CURLM_OK)
          break;
      }
      if (curl_multi_remove_handle(multi, curl) != CURLM_OK) return CURLE_FAILED_INIT;
      return result;
    }

  } // namespace

  // 同一客户端的连续请求可能由不同工作线程执行。每次调用独占一个 multi，
  // 只在取还空闲连接时加锁，空闲缓存用完时并发调用仍可直接建连。
  struct ModelClient::Connections
  {
    struct Cleanup { void operator()(CURLM *multi) const { curl_multi_cleanup(multi); } };
    using Handle = std::unique_ptr<CURLM, Cleanup>;
    std::mutex mutex;
    std::array<Handle, 4> idle;
    std::size_t count = 0;

    Handle Take()
    {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (count) return std::move(idle[--count]);
      }
      return Handle(curl_multi_init());
    }

    void Put(Handle handle)
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (count < idle.size()) idle[count++] = std::move(handle);
    }
  };

  ModelClient::~ModelClient() = default;

  bool ModelClient::SupportsReasoningEffort() const
  {
    return Capabilities(config_).reasoning_effort;
  }

  bool ModelClient::SupportsPrefixCompletion(bool reasoning_only) const
  {
    const auto capabilities = Capabilities(config_);
    return reasoning_only ? capabilities.reasoning_prefix : capabilities.body_prefix;
  }

  Result<ChatResponse> ModelClient::Call(const ChatRequest &request, const TextSink *sink,
                                         const CancelToken &cancel, const TextSink *reasoning_sink) const
  {
    const auto &config = config_;
    const auto &key = api_key_;
    std::optional<Transfer> transfer_state;
    auto with_accounting = [&transfer_state](Error error)
    {
      if (transfer_state)
      {
        error.usage = transfer_state->response.usage;
        error.upstream_called = transfer_state->upstream_called;
        if (transfer_state->finish_seen) error.finish_reason = transfer_state->response.finish_reason;
      }
      return error;
    };
    try
    {
      if (cancel.Requested())
        return Failure(ErrorCode::Cancelled, "生成已停止。", CHAT_NOTIFY_LOC);
      if (request.reasoning_effort && !SupportsReasoningEffort())
        return Failure(ErrorCode::UnsupportedFeature, "该模型不支持设置思考强度。", CHAT_NOTIFY_LOC);
      auto text_budget = chat::kMaxAssistantTextBytes;
      const bool reasoning_prefix = request.prefix && !chat::HasMeaningfulText(request.prefix->content);
      if (request.prefix)
      {
        if (!SupportsPrefixCompletion(reasoning_prefix))
          return Failure(ErrorCode::UnsupportedFeature, "该模型不支持继续生成。", CHAT_NOTIFY_LOC);
        const auto saved_bytes = request.prefix->content.size() + request.prefix->reasoning.size();
        if (saved_bytes >= text_budget)
          return Failure(ErrorCode::ResourceLimit, "模型回复正文与思考合计超过大小限制。", CHAT_NOTIFY_LOC);
        text_budget -= saved_bytes;
      }
      if (sink && !*sink)
        return Failure(ErrorCode::InvalidRequest, "流式回调为空。", CHAT_NOTIFY_LOC);
      if (request.messages.empty() || request.messages.size() > 200)
        throw std::invalid_argument("消息数量无效");
      for (const auto &message : request.messages)
      {
        if (message.content.empty()) throw std::invalid_argument("消息内容为空");
        if (!message.images.empty() && (!SupportsImageInput() || message.role != Role::User))
          return Failure(ErrorCode::UnsupportedFeature, "该模型的用户消息不支持图片输入。", CHAT_NOTIFY_LOC);
        RoleName(message.role);
      }
      const auto payload = RequestBody(request, sink != nullptr).dump();
      auto curl = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>(curl_easy_init(), curl_easy_cleanup);
      if (!curl)
        return Failure(ErrorCode::Internal, "无法创建模型请求。", CHAT_NOTIFY_LOC);
      auto headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>(nullptr, curl_slist_free_all);
      auto add_header = [&headers](const std::string &line)
      {
        auto *next = curl_slist_append(headers.get(), line.c_str());
        if (!next)
          throw std::bad_alloc();
        headers.release();
        headers.reset(next);
      };
      add_header("Content-Type: application/json");
      add_header(sink ? "Accept: text/event-stream" : "Accept: application/json");
      for (const auto &header : AuthHeaders(key)) add_header(header);
      auto url = request.prefix ? PrefixUrl(config.base_url, Endpoint()) : config.base_url + Endpoint();
      auto &transfer = transfer_state.emplace(config, cancel, sink, reasoning_sink, text_budget);
      if (sink)
      {
        auto parse_event = [this, &transfer](const SseEvent &event)
        {
          try { return ParseEvent(event, transfer); }
          catch (const std::domain_error &) { transfer.failure = Failure(ErrorCode::UnsupportedFeature, "当前只支持文字回复。", CHAT_NOTIFY_LOC); }
          catch (const Json::exception &) { transfer.failure = Failure(ErrorCode::InvalidResponse, "模型流数据格式异常。", CHAT_NOTIFY_LOC); }
          catch (const std::invalid_argument &) { transfer.failure = Failure(ErrorCode::InvalidResponse, "模型流数据格式异常。", CHAT_NOTIFY_LOC); }
          catch (...) { transfer.failure = Failure(ErrorCode::Internal, "流式回调执行失败。", CHAT_NOTIFY_LOC); }
          return false;
        };
        transfer.parser = std::make_unique<SseParser>(parse_event, config.max_sse_event_bytes);
      }
      curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
      curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, payload.c_str());
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
      curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, static_cast<long>(config.timeout.count()));
      curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(config.connect_timeout.count()));
      curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, Write);
      curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &transfer);
      curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, Header);
      curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &transfer);
      curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
      curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, Progress);
      curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &transfer);
      curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "http,https");
      if (curl_easy_setopt(curl.get(), CURLOPT_PREREQFUNCTION, BeforeRequest) != CURLE_OK ||
          curl_easy_setopt(curl.get(), CURLOPT_PREREQDATA, &transfer) != CURLE_OK)
        return Failure(ErrorCode::Internal, "无法配置模型请求。", CHAT_NOTIFY_LOC);
      auto multi = connections_->Take();
      auto code = Perform(multi.get(), curl.get(), transfer);
      if (code == CURLE_OK)
        connections_->Put(std::move(multi));
      else if (transfer.terminal)
        code = CURLE_OK; // 模型已正常结束，未收完的 HTTP 连接随 multi 释放。
      long status = 0;
      curl_off_t uploaded = 0;
      curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
      curl_easy_getinfo(curl.get(), CURLINFO_SIZE_UPLOAD_T, &uploaded);
      // A connection attempt alone does not establish that the generation was sent.
      transfer.upstream_called = transfer.upstream_called || status >= 200 || uploaded > 0;
      Json body;
      if (!transfer.body.empty())
      {
        body = Json::parse(transfer.body, nullptr, false);
        ReadUsage(body, transfer);
      }
      if (cancel.Requested())
        return with_accounting(Failure(ErrorCode::Cancelled, "生成已停止。", CHAT_NOTIFY_LOC));
      if (sink && code == CURLE_OPERATION_TIMEDOUT)
      {
        if (transfer.idle_timed_out)
          return with_accounting(Failure(ErrorCode::StreamIdleTimeout, "模型流式响应空闲超时，请重试。", CHAT_NOTIFY_LOC));
        if (config.connect_timeout < config.timeout && !TransferStarted(curl.get()))
          return with_accounting(Failure(ErrorCode::ConnectTimeout, "连接模型服务超时，请重试。", CHAT_NOTIFY_LOC));
        return with_accounting(Failure(ErrorCode::Timeout, "模型请求超时：已达到单次调用总时限，请重试。", CHAT_NOTIFY_LOC));
      }
      if (status >= 300)
      {
        const auto classified = detail::ClassifyModelHttpError(status, body, reasoning_prefix, code == CURLE_OK);
        auto error = [&] {
          switch (classified)
          {
          case ErrorCode::Authentication:
            return Failure(classified, "模型认证失败，请检查后端密钥配置。", CHAT_NOTIFY_LOC);
          case ErrorCode::RateLimited:
            return Failure(classified, "模型请求过于频繁，请稍后重试。", CHAT_NOTIFY_LOC);
          case ErrorCode::UnsupportedReasoningPrefix:
            return Failure(classified, "当前模型不支持从思考继续生成，请重新生成。", CHAT_NOTIFY_LOC);
          case ErrorCode::ContextLengthExceeded:
            return Failure(classified, "对话内容超过模型上下文长度，请缩短本次输入，或新建对话继续。", CHAT_NOTIFY_LOC);
          case ErrorCode::ResourceLimit:
            return Failure(classified, "模型服务拒绝了过大的请求，请缩短输入后重试。", CHAT_NOTIFY_LOC);
          default:
            return Failure(classified, "模型服务暂时不可用，请稍后重试。", CHAT_NOTIFY_LOC);
          }
        }();
        error.http_status = static_cast<int>(status);
        return with_accounting(std::move(error));
      }
      if (transfer.failure)
        return with_accounting(std::move(*transfer.failure));
      if (code != CURLE_OK)
      {
        if (code == CURLE_OPERATION_TIMEDOUT)
          return with_accounting(Failure(ErrorCode::Timeout, "模型请求超时，请重试。", CHAT_NOTIFY_LOC));
        if (sink && status >= 200 && status < 300 && transfer.content_type.find("text/event-stream") != std::string::npos)
          return with_accounting(Failure(ErrorCode::Transport, "模型流意外中断，请重试。", CHAT_NOTIFY_LOC));
        return with_accounting(Failure(ErrorCode::Transport, "无法连接模型服务或传输中断，请重试。", CHAT_NOTIFY_LOC));
      }
      if (sink)
      {
        transfer.parser->Finish();
        if (!transfer.terminal)
          return with_accounting(Failure(ErrorCode::InvalidResponse, "模型流意外中断，请重试。", CHAT_NOTIFY_LOC));
      }
      else
      {
        if (body.is_discarded())
          return with_accounting(Failure(ErrorCode::InvalidResponse, "模型回复格式异常。", CHAT_NOTIFY_LOC));
        ParseBody(body, transfer);
      }
      if (transfer.failure)
        return with_accounting(std::move(*transfer.failure));
      if (!chat::HasMeaningfulText(transfer.response.reply) && (!request.prefix || reasoning_prefix) &&
          transfer.response.finish_reason != FinishReason::Refusal
          && transfer.response.finish_reason != FinishReason::Length)
        return with_accounting(Failure(ErrorCode::InvalidResponse, "模型没有返回文字回复。", CHAT_NOTIFY_LOC));
      return std::move(transfer.response);
    }
    catch (const std::domain_error &)
    {
      return with_accounting(Failure(ErrorCode::UnsupportedFeature, "当前模型不支持此消息格式。", CHAT_NOTIFY_LOC));
    }
    catch (const Json::exception &)
    {
      return with_accounting(Failure(ErrorCode::InvalidResponse, "模型回复格式异常。", CHAT_NOTIFY_LOC));
    }
    catch (const std::invalid_argument &)
    {
      return with_accounting(Failure(ErrorCode::InvalidRequest, "消息格式无效。", CHAT_NOTIFY_LOC));
    }
    catch (...)
    {
      return with_accounting(Failure(ErrorCode::Internal, "模型调用失败，请重试。", CHAT_NOTIFY_LOC));
    }
  }

  ModelClient::ModelClient(ModelConfig config, std::string api_key)
      : config_(std::move(config)), api_key_(std::move(api_key)), connections_(std::make_unique<Connections>())
  {
    InitCurl();
  }

  std::vector<std::string> ModelClient::AuthHeaders(const std::string &key) const
  {
    return {"Authorization: Bearer " + key};
  }

  Result<ChatResponse> ModelClient::Generate(const ChatRequest &request, const CancelToken &cancel) const
  {
    return Call(request, nullptr, cancel);
  }

  Result<ChatResponse> ModelClient::Stream(const ChatRequest &request, const TextSink &sink,
                                           const CancelToken &cancel, const TextSink &reasoning_sink) const
  {
    return Call(request, &sink, cancel, reasoning_sink ? &reasoning_sink : nullptr);
  }

} // namespace ai
