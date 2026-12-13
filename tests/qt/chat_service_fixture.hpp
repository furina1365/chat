#pragma once

#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrlQuery>
#include <QtTest>

#include <utility>

namespace qt_test {

inline const QByteArray kSessionCookie = "example_chat_session=qt-test-token";
inline const QByteArray kSessionId = "qt-test-session";
inline const QString kPartialReply = QStringLiteral("这是第一段。");
inline const QString kFinalDelta = QStringLiteral("这是下一段🙂。");

struct Request {
  QByteArray method;
  QByteArray path;
  QUrlQuery query;
  QHash<QByteArray, QByteArray> headers;
  QJsonObject body;
};

class ChatService : public QTcpServer {
public:
  ChatService()
  {
    connect(this, &QTcpServer::newConnection, this, [this] {
      while (auto* socket = nextPendingConnection()) {
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer = QByteArray{}]() mutable {
          buffer += socket->readAll();
          receive(socket, buffer);
        });
      }
    });
  }

  QUrl url() const { return QUrl(QStringLiteral("http://127.0.0.1:%1").arg(serverPort())); }

  QList<Request> requestsFor(const QByteArray& method, const QByteArray& path) const
  {
    QList<Request> matching;
    for (const auto& request : requests) {
      if (request.method == method && request.path == path) matching.append(request);
    }
    return matching;
  }

  void sendFirstDelta()
  {
    QVERIFY(replySocket_ && replySocket_->state() == QAbstractSocket::ConnectedState);
    replyText_ += kPartialReply;
    chunk(replySocket_, event("delta", {{"text", kPartialReply}}));
  }

  void sendFinalDelta()
  {
    QVERIFY(replySocket_ && replySocket_->state() == QAbstractSocket::ConnectedState);
    replyText_ += kFinalDelta;
    const auto delta = event("delta", {{"text", kFinalDelta}});
    const auto split = delta.indexOf(QStringLiteral("🙂").toUtf8()) + 1;
    QVERIFY(split > 0);
    chunk(replySocket_, delta.first(split));
    chunk(replySocket_, delta.sliced(split));
  }

  void finishReply(bool deliverTerminal = true)
  {
    QVERIFY(replySocket_ && replySocket_->state() == QAbstractSocket::ConnectedState);
    replyState_ = QStringLiteral("completed");
    if (replyConversation_ == "42") {
      historyReplyId_ = replyAssistant_;
      historyReplyText_ = replyText_;
      allowContinuation = false;
    }
    if (deliverTerminal) {
      auto done = replyIds();
      done.insert("finish_reason", "stop");
      done.insert("truncated", false);
      chunk(replySocket_, event("done", done));
    }
    replySocket_->write("0\r\n\r\n");
    replySocket_->disconnectFromHost();
  }

  bool replyConnectionClosed() const
  {
    return !replySocket_ || replySocket_->state() == QAbstractSocket::UnconnectedState;
  }

  bool turnstileEnabled = false;
  bool configAvailable = true;
  bool deferFirstDelta = false;
  bool rejectNextReply = false;
  bool rejectNextRename = false;
  bool paginateHistory = false;
  bool rejectNextDetail = false;
  bool showReplyVersions = false;
  bool allowContinuation = false;
  int modelsSessionError = 0;
  QList<Request> requests;
  struct Asset {
    QByteArray contentType;
    QByteArray data;
  };
  QHash<QByteArray, Asset> assets;
  QUrl redirectTarget;

private:
  static void json(QTcpSocket* socket, const QByteArray& status, const QJsonObject& body,
                   const QByteArray& headers = {})
  {
    const auto payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    socket->write("HTTP/1.1 " + status + "\r\nConnection: close\r\nContent-Type: application/json\r\n" +
                  headers + "Content-Length: " + QByteArray::number(payload.size()) + "\r\n\r\n" + payload);
    socket->disconnectFromHost();
  }

  static QByteArray event(const QByteArray& name, const QJsonObject& data)
  {
    return "event: " + name + "\r\ndata: " + QJsonDocument(data).toJson(QJsonDocument::Compact) + "\r\n\r\n";
  }

  static void chunk(QTcpSocket* socket, const QByteArray& payload)
  {
    socket->write(QByteArray::number(payload.size(), 16) + "\r\n" + payload + "\r\n");
  }

  QJsonObject newConversation() const
  {
    return {{"id", "43"}, {"title", title_}, {"updated_at", 2}};
  }

  QJsonObject historicalConversation() const
  {
    return {{"id", "42"}, {"title", historyTitle_}, {"updated_at", 1}};
  }

  QJsonObject replyIds() const
  {
    return {{"conversation_id", replyConversation_}, {"user_message_id", replyUser_}, {"assistant_message_id", replyAssistant_},
            {"user_created_at", 2}};
  }

  void receive(QTcpSocket* socket, const QByteArray& buffer)
  {
    const auto end = buffer.indexOf("\r\n\r\n");
    if (end < 0) return;
    const auto lines = buffer.first(end).split('\n');
    const auto target = lines.first().trimmed().split(' ');
    if (target.size() != 3) {
      json(socket, "400 Bad Request", {{"error", "Invalid request line"}});
      return;
    }

    const auto url = QUrl::fromEncoded(target[1]);
    Request request{target[0], url.path().toUtf8(), QUrlQuery(url), {}, {}};
    for (qsizetype i = 1; i < lines.size(); ++i) {
      const auto& line = lines[i];
      const auto colon = line.indexOf(':');
      if (colon < 0) continue;
      request.headers.insert(line.first(colon).toLower(), line.sliced(colon + 1).trimmed());
    }
    const auto contentLength = request.headers.value("content-length").toLongLong();
    if (contentLength < 0) {
      json(socket, "400 Bad Request", {{"error", "Invalid content length"}});
      return;
    }
    const auto bodyStart = end + 4;
    if (buffer.size() - bodyStart < contentLength) return;
    request.body = QJsonDocument::fromJson(buffer.mid(bodyStart, contentLength)).object();
    requests.append(request);
    respond(socket, request);
  }

  void respond(QTcpSocket* socket, const Request& request)
  {
    if (request.method == "GET" && request.path == "/redirect" && !redirectTarget.isEmpty()) {
      socket->write("HTTP/1.1 302 Found\r\nLocation: " + redirectTarget.toEncoded() +
                    "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
      socket->disconnectFromHost();
      return;
    }
    if (request.method == "GET" && assets.contains(request.path)) {
      const auto& asset = assets[request.path];
      socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: " + asset.contentType +
                    "\r\nContent-Length: " + QByteArray::number(asset.data.size()) + "\r\n\r\n" + asset.data);
      socket->disconnectFromHost();
      return;
    }
    if (request.method == "GET" && request.path == "/api/auth/me") {
      if (request.headers.value("cookie") != kSessionCookie) {
        json(socket, "401 Unauthorized", {{"code", "unauthenticated"}, {"error", "未登录。"}});
      } else {
        json(socket, "200 OK", {{"session_id", QString::fromLatin1(kSessionId)}, {"user", user()}});
      }
      return;
    }
    if (request.method == "GET" && request.path == "/api/auth/config") {
      if (!configAvailable) {
        json(socket, "503 Service Unavailable", {{"error", "登录配置暂不可用。"}});
        return;
      }
      json(socket, "200 OK", {{"registration_enabled", true}, {"turnstile", QJsonObject{
          {"enabled", turnstileEnabled}, {"site_key", turnstileEnabled ? "fixture-site-key" : ""}}}});
      return;
    }
    if (request.method == "POST" && request.path == "/api/auth/login") {
      if (turnstileEnabled) {
        json(socket, "403 Forbidden", {{"code", "turnstile_failed"}, {"error", "请完成人机验证。"}});
        return;
      }
      if (request.headers.value("x-chat-request") != "1" || request.body.value("password") != "test-password") {
        json(socket, "401 Unauthorized", {{"error", "用户名或密码错误。"}});
        return;
      }
      json(socket, "200 OK", {{"session_id", QString::fromLatin1(kSessionId)}, {"user", user()}},
           "Set-Cookie: " + kSessionCookie + "; Path=/; HttpOnly; SameSite=Lax\r\n");
      return;
    }
    if (request.headers.value("cookie") != kSessionCookie || request.headers.value("x-chat-session") != kSessionId) {
      json(socket, "401 Unauthorized", {{"error", "未登录。"}});
      return;
    }
    if (request.method == "GET" && request.path == "/api/auth/chat-credential") {
      json(socket, "200 OK", {{"enabled", false}});
      return;
    }
    static const QByteArray note = "会议\n记录";
    if (request.method == "GET" && request.path == "/api/library/items") {
      const QJsonObject item{{"id", "17"}, {"kind", "text"}, {"name", "会议纪要"}, {"size", note.size()}};
      json(socket, "200 OK", {{"items", QJsonArray{item}}, {"next_before", QJsonValue::Null},
                              {"used_bytes", note.size()}, {"quota_bytes", 4096}, {"max_text_bytes", 1024},
                              {"max_file_bytes", 2048}, {"default_access", "owner"}});
      return;
    }
    if (request.method == "GET" && request.path == "/api/library/content" && request.query.queryItemValue("id") == "17") {
      socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: text/plain; charset=utf-8\r\n"
                    "Content-Length: " + QByteArray::number(note.size()) + "\r\n\r\n" + note);
      socket->disconnectFromHost();
      return;
    }
    if (request.method == "GET" && request.path == "/api/models") {
      if (modelsSessionError == 401) {
        json(socket, "401 Unauthorized", {{"code", "unauthenticated"}, {"error", "未登录。"}});
        return;
      }
      if (modelsSessionError == 409) {
        json(socket, "409 Conflict", {{"code", "session_changed"}, {"error", "会话已切换。"}});
        return;
      }
      json(socket, "200 OK", {{"models", QJsonArray{
          QJsonObject{{"provider", "test"}, {"model", "small"}},
          QJsonObject{{"provider", "test"}, {"model", "large"}, {"reasoning_efforts", QJsonArray{"high", "max"}}}}}});
      return;
    }
    if (request.method == "GET" && request.path == "/api/conversations") {
      QJsonArray items;
      if (!historyDeleted_) items.append(historicalConversation());
      if (!title_.isEmpty()) items.prepend(newConversation());
      QJsonValue next = QJsonValue::Null;
      if (paginateHistory && !request.query.hasQueryItem("before_id")) {
        next = QJsonObject{{"before_updated_at", "1"}, {"before_id", "42"}};
      } else if (paginateHistory) {
        items.append(QJsonObject{{"id", "7"}, {"title", "第二页较旧对话"}, {"updated_at", 0}});
        items.append(QJsonObject{{"id", "11"}, {"title", "第二页较新对话"}, {"updated_at", 0}});
      }
      json(socket, "200 OK", {{"items", items}, {"next", next}});
      return;
    }
    if (request.method == "GET" && request.path == "/api/conversation") {
      conversation(socket, request.query.queryItemValue("id"));
      return;
    }
    if (request.method == "POST" && request.path == "/api/conversations") {
      title_ = request.body.value("title").toString();
      json(socket, "201 Created", {{"conversation", newConversation()}});
      return;
    }
    if (request.method == "POST" && request.path == "/api/conversation/rename" &&
        request.body.value("conversation_id") == "42") {
      if (std::exchange(rejectNextRename, false)) {
        json(socket, "503 Service Unavailable", {{"error", "暂时无法保存对话标题。"}});
      } else {
        historyTitle_ = request.body.value("title").toString();
        json(socket, "200 OK", {{"ok", true}});
      }
      return;
    }
    if (request.method == "POST" && request.path == "/api/conversation/delete" &&
        request.body.value("conversation_id") == "42") {
      historyDeleted_ = true;
      json(socket, "200 OK", {{"ok", true}});
      return;
    }
    if (request.method == "POST" && request.path == "/api/conversation/select" && showReplyVersions &&
        request.body.value("conversation_id") == "42") {
      historyReplyId_ = request.body.value("message_id").toString();
      historyReplyText_ = historyReplyId_ == "93" ? QStringLiteral("另一版历史回答") : QStringLiteral("历史回答");
      conversation(socket, QStringLiteral("42"));
      return;
    }
    if (request.method == "POST" && request.path == "/api/chat") {
      startReply(socket, request);
      return;
    }
    if (request.method == "POST" && request.path == "/api/chat/stop" && replySocket_ &&
        request.body == QJsonObject{{"conversation_id", "43"}, {"request_id", replyRequestId_}}) {
      replyState_ = QStringLiteral("interrupted");
      json(socket, "200 OK", {{"ok", true}});
      return;
    }
    if (request.path.startsWith("/api/auth/") || request.path == "/api/token-usage") {
      account(socket, request);
      return;
    }
    json(socket, "404 Not Found", {{"error", "Unexpected request"}});
  }

  void conversation(QTcpSocket* socket, const QString& id)
  {
    if (std::exchange(rejectNextDetail, false)) {
      json(socket, "503 Service Unavailable", {{"error", "对话暂时无法读取。"}});
      return;
    }
    if (id == "42" && !historyDeleted_) {
      QJsonObject reply{{"id", historyReplyId_}, {"role", "assistant"}, {"content", historyReplyText_},
                        {"state", "completed"}, {"provider", "test"}, {"model", "large"},
                        {"reasoning_effort", "max"}, {"created_at", 1}};
      if (allowContinuation) reply.insert("continue_from", "history-etag");
      if (showReplyVersions) {
        const bool first = historyReplyId_ == "92";
        reply.insert("versions", QJsonObject{{"index", first ? 1 : 2}, {"total", 2},
                                             {"previous_id", first ? QJsonValue::Null : QJsonValue("92")},
                                             {"next_id", first ? QJsonValue("93") : QJsonValue::Null}});
      }
      json(socket, "200 OK", {{"conversation", historicalConversation()},
          {"messages", QJsonArray{
              QJsonObject{{"id", "91"}, {"role", "user"}, {"content", "历史问题"}, {"created_at", 1}},
              reply}}});
      return;
    }
    if (id != "43" || title_.isEmpty()) {
      json(socket, "404 Not Found", {{"error", "Unknown conversation"}});
      return;
    }
    QJsonArray messages;
    if (!replyState_.isEmpty()) {
      messages.append(QJsonObject{{"id", "101"}, {"role", "user"}, {"content", question_}, {"created_at", 2}});
      QJsonObject message{{"id", "102"}, {"role", "assistant"}, {"content", replyText_}, {"created_at", 2},
                          {"state", replyState_}, {"provider", "test"}, {"model", "small"}};
      if (replyState_ == "interrupted") {
        message.insert("interrupted", true);
        message.insert("error", "生成已停止。");
      }
      messages.append(message);
    }
    json(socket, "200 OK", {{"conversation", newConversation()}, {"messages", messages}});
  }

  QJsonObject user() const
  {
    return {{"id", "1"}, {"username", username_}, {"email", email_}};
  }

  void account(QTcpSocket* socket, const Request& request)
  {
    if (request.method == "GET" && request.path == "/api/token-usage") {
      json(socket, "200 OK", {{"personal", QJsonObject{{"confirmed_tokens", 12}, {"limit", 50}, {"missing_usage", true}}},
                             {"site", QJsonObject{{"confirmed_tokens", 30}, {"limit", 100}, {"missing_usage", false}}}});
    } else if (request.method == "POST" && request.path == "/api/auth/logout") {
      json(socket, "200 OK", {{"ok", true}},
           "Set-Cookie: example_chat_session=; Max-Age=0; Path=/; HttpOnly; SameSite=Lax\r\n");
    } else if (request.method == "POST" && request.path == "/api/auth/username") {
      username_ = request.body.value("username").toString();
      json(socket, "200 OK", {{"user", user()}});
    } else if (request.method == "POST" && request.path == "/api/auth/password") {
      json(socket, "200 OK", {{"ok", true}});
    } else if (request.method == "POST" && request.path == "/api/auth/password/verify") {
      if (request.body.value("password") == "test-password") {
        emailVerified_ = true;
        json(socket, "200 OK", {{"ok", true}, {"expires_in", 180}});
      } else {
        json(socket, "401 Unauthorized", {{"code", "invalid_credentials"}, {"error", "当前密码错误。"}});
      }
    } else if (request.method == "POST" && request.path == "/api/auth/email/code" && emailVerified_) {
      json(socket, "200 OK", {{"ok", true}});
    } else if (request.method == "POST" && request.path == "/api/auth/email/bind" && emailVerified_) {
      if (request.body.value("code") != "012345") {
        json(socket, "400 Bad Request", {{"code", "invalid_code"}, {"error", "验证码错误。"}});
        return;
      }
      email_ = request.body.value("email").toString();
      json(socket, "200 OK", {{"user", user()}});
    } else if (request.method == "GET" && request.path == "/api/auth/sessions") {
      QJsonArray devices{QJsonObject{{"id", "qt-test-session"}, {"current", true}, {"user_agent", "Chat-Qt/1.0"}}};
      if (!otherDeviceRevoked_) {
        devices.append(QJsonObject{{"id", "other-device"}, {"current", false}, {"user_agent", "Mobile Safari"}});
      }
      json(socket, "200 OK", {{"items", devices}, {"next_cursor", "0"}});
    } else if (request.method == "POST" && request.path == "/api/auth/sessions/revoke" &&
               request.body.value("session_id") == "other-device") {
      otherDeviceRevoked_ = true;
      json(socket, "200 OK", {{"ok", true}});
    } else {
      json(socket, "404 Not Found", {{"error", "Unexpected account request"}});
    }
  }

  void startReply(QTcpSocket* socket, const Request& request)
  {
    if (std::exchange(rejectNextReply, false)) {
      json(socket, "503 Service Unavailable", {{"error", "模型暂不可用，请重试。"}});
      return;
    }
    replySocket_ = socket;
    replyRequestId_ = request.body.value("request_id").toString();
    replyConversation_ = request.body.value("conversation_id").toString();
    const bool history = replyConversation_ == "42";
    const auto continuation = request.body.value("continue_message_id").toString();
    replyUser_ = history ? QStringLiteral("91") : QStringLiteral("101");
    replyAssistant_ = history ? (continuation.isEmpty() ? QStringLiteral("94") : continuation) : QStringLiteral("102");
    question_ = request.body.value("content").toString();
    replyText_ = continuation.isEmpty() ? QString{} : historyReplyText_;
    socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: text/event-stream\r\n"
                  "Transfer-Encoding: chunked\r\n\r\n");
    chunk(socket, ": connected\r\n\r\n" + event("meta", replyIds()));
    if (!deferFirstDelta) sendFirstDelta();
  }

  QString historyTitle_ = QStringLiteral("历史对话");
  QString historyReplyId_ = QStringLiteral("92");
  QString historyReplyText_ = QStringLiteral("历史回答");
  QString username_ = QStringLiteral("demo_user");
  QJsonValue email_ = QJsonValue::Null;
  bool emailVerified_ = false;
  bool otherDeviceRevoked_ = false;
  bool historyDeleted_ = false;
  QString title_;
  QString question_;
  QString replyText_;
  QString replyState_;
  QString replyRequestId_;
  QString replyConversation_;
  QString replyUser_;
  QString replyAssistant_;
  QPointer<QTcpSocket> replySocket_;
};

}  // namespace qt_test
