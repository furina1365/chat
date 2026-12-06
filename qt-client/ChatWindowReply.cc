#include "ChatWindow.hpp"

#include "ChatTranscript.hpp"
#include "ConversationList.hpp"

#include <QJsonDocument>
#include <QLabel>
#include <QNetworkReply>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTimer>
#include <QUuid>

#include <algorithm>

bool ChatWindow::conversationBusy() const
{
  return !conversationReady_ || loadingConversation_ || selectingReply_ || serverGenerating_ ||
         pendingReplies_.contains(conversationId_);
}

bool ChatWindow::unansweredQuestion() const
{
  return messages_ && !messages_->isEmpty() && messages_->last().toObject().value("role") == "user";
}

void ChatWindow::retryChat()
{
  if (conversationLoadFailed_) {
    loadConversation();
    return;
  }
  if (unansweredQuestion()) {
    requestReplyAction(false);
    return;
  }
  const auto retry = unconfirmedReplies_.value(conversationId_);
  if (!retry.id.isEmpty() && !conversationBusy()) {
    const auto& request = retry.request;
    const auto target = request.value("continue_message_id").toString();
    if (!target.isEmpty()) {
      requestReplyAction(true);
      return;
    }
    const auto content = request.value("content").toString();
    if (!content.isEmpty()) {
      const ModelChoice model{request.value("provider").toString(), request.value("model").toString(),
                              request.value("reasoning_effort").toString()};
      if (composer_->toPlainText().trimmed() == content) beginStream(ReplyKind::Send, {{"content", content}}, model);
      else sendMessage();
      return;
    }
  }
  requestReplyAction(false);
}

bool ChatWindow::validateContext(const QString& prompt, bool replaceReply)
{
  const auto count = messages_ ? messages_->size() : 0;
  const auto keep = replaceReply && count > 0 && messages_->last().toObject().value("role") == "assistant"
      ? count - 1 : count;
  qsizetype userBytes = prompt.toUtf8().size();
  qsizetype assistantBytes = 0;
  for (qsizetype i = 0; i < keep; ++i) {
    const auto message = messages_->at(i).toObject();
    const auto size = message.value("content").toString().toUtf8().size();
    if (message.value("role") == "user") userBytes += size;
    else assistantBytes += size;
  }
  if (prompt.size() > kMaxPromptLength) {
    status_->setText(tr("消息最多可输入 20,000 个字符，请缩短内容后发送。"));
    return false;
  }
  if (keep + !prompt.isEmpty() <= 200 && userBytes <= 240 * 1024 && assistantBytes <= 4 * 1024 * 1024) return true;
  status_->setText(tr("对话内容过长，请新建对话继续。"));
  return false;
}

void ChatWindow::selectReply(const QString& path)
{
  if (conversationBusy() || !messages_) return;
  const auto source = path.section('/', 0, 0);
  const auto target = path.section('/', 1, 1);
  if (source.isEmpty() || target.isEmpty()) return;
  bool linked = false;
  for (const auto& value : *messages_) {
    const auto message = value.toObject();
    if (message.value("id").toString() != source) continue;
    const auto versions = message.value("versions").toObject();
    linked = versions.value("previous_id").toString() == target || versions.value("next_id").toString() == target;
    break;
  }
  if (!linked || !messagePositions_.contains(source)) return;
  QTextCursor old(transcript_->document());
  old.setPosition(messagePositions_.value(source));
  const int top = transcript_->cursorRect(old).top();
  selectingReply_ = true;
  status_->clear();
  redrawTranscript(false);
  updateControls();
  const auto epoch = conversationEpoch_;
  const auto id = conversationId_;
  receiveJson(api_.post("/api/conversation/select", {{"conversation_id", id}, {"message_id", target}}),
              [this, epoch, id, target, top](const ApiResponse& response) {
    if (epoch != conversationEpoch_) return;
    selectingReply_ = false;
    if (reportError(response)) {
      redrawTranscript(false);
      if (response.status == 409 && !response.sessionEnded()) loadConversation();
      updateControls();
      return;
    }
    replyNotices_.remove(id);
    keepCurrentTurn_ = alignCurrentTurn_ = false;
    applyConversation(response.data, true);
    if (messagePositions_.contains(target)) {
      QTextCursor selected(transcript_->document());
      selected.setPosition(messagePositions_.value(target));
      auto* scroll = transcript_->verticalScrollBar();
      scroll->setValue(scroll->value() + transcript_->cursorRect(selected).top() - top);
    }
    updateControls();
  });
}

void ChatWindow::requestReplyAction(bool continuing)
{
  if (conversationId_.isEmpty() || conversationBusy() || !messages_ || messages_->isEmpty()) return;
  const auto last = messages_->last().toObject();
  const auto id = last.value("id").toString();
  if (continuing) {
    const auto version = last.value("continue_from").toString();
    if (last.value("role") == "assistant" && !id.isEmpty() && !version.isEmpty()) {
      beginStream(ReplyKind::Continue, {{"continue_message_id", id}, {"continue_from", version}}, {}, id);
    }
    return;
  }
  const qsizetype question = messages_->size() - (last.value("role") == "assistant" ? 2 : 1);
  if (question < 0 || !validateContext({}, true)) return;
  if (!models_->hasModels()) {
    status_->setText(tr("当前模型不可用，请切换模型后重试。"));
    return;
  }
  const auto user = messages_->at(question).toObject();
  const auto userId = user.value("id").toString();
  if (user.value("role") == "user" && !userId.isEmpty()) {
    beginStream(ReplyKind::Regenerate, {{"regenerate_message_id", userId}}, models_->selection());
  }
}

void ChatWindow::sendMessage()
{
  if (!sendButton_->isEnabled()) return;
  const auto content = composer_->toPlainText().trimmed();
  if (!validateContext(content)) return;
  const auto model = models_->selection();
  if (!conversationId_.isEmpty()) {
    beginStream(ReplyKind::Send, {{"content", content}}, model);
    return;
  }

  creatingConversation_ = true;
  status_->setText(tr("正在新建对话…"));
  updateControls();
  const auto codePoints = content.simplified().toUcs4();
  auto name = content.simplified();
  if (codePoints.size() > 28) {
    qsizetype symbols = 0;
    qsizetype end = 0;
    while (symbols++ < 28) {
      end += name.at(end).isHighSurrogate() && end + 1 < name.size() && name.at(end + 1).isLowSurrogate() ? 2 : 1;
    }
    name.truncate(end);
  }
  receiveJson(api_.post("/api/conversations", {{"title", name}}), [this, content, model](const ApiResponse& response) {
    creatingConversation_ = false;
    if (reportError(response)) {
      updateControls();
      return;
    }
    const auto conversation = response.data.value("conversation").toObject();
    conversationId_ = conversation.value("id").toString();
    if (conversationId_.isEmpty()) {
      status_->setText(tr("服务器未返回新对话的 ID。"));
      updateControls();
      return;
    }
    ++conversationEpoch_;
    drafts_.remove(QString{});
    modelEdits_.remove(QString{});
    modelEdits_.insert(conversationId_, model);
    title_->setText(conversation.value("title").toString());
    {
      const QSignalBlocker blocked(history_);
      history_->setCurrentItem(history_->upsert(conversationId_, title_->text(), conversation.value("updated_at").toInteger()));
      history_->sortItems(Qt::DescendingOrder);
    }
    beginStream(ReplyKind::Send, {{"content", content}}, model);
    loadHistory();
  });
}

void ChatWindow::beginStream(ReplyKind kind, QJsonObject request, const ModelChoice& model, const QString& target)
{
  const auto id = conversationId_;
  request.insert("stream", true);
  request.insert("conversation_id", id);
  if (kind != ReplyKind::Continue) {
    request.insert("provider", model.provider);
    request.insert("model", model.model);
    if (!model.reasoningEffort.isEmpty()) request.insert("reasoning_effort", model.reasoningEffort);
  }
  auto& retry = unconfirmedReplies_[id];
  if (request != retry.request) retry = {request, QUuid::createUuid().toString(QUuid::WithoutBraces)};
  request.insert("request_id", retry.id);

  auto flight = std::make_shared<ReplyStream>();
  flight->kind = kind;
  flight->requestId = retry.id;
  flight->target = target;
  flight->history = messages_.value_or(QJsonArray{});
  if (kind == ReplyKind::Send) {
    flight->pendingText = composer_->toPlainText();
    flight->showPendingUser = true;
    composer_->clear();
    drafts_.remove(id);
  }
  replyNotices_.remove(id);
  settledReply_.reset();
  auto* reply = api_.post("/api/chat", request, true);
  flight->reply = reply;
  pendingReplies_.insert(id, flight);
  connect(reply, &QNetworkReply::readyRead, this, [this, id, flight] {
    if (pendingReplies_.value(id) == flight) readStream(id, *flight);
  });
  connect(reply, &QNetworkReply::finished, this, [this, id, flight, reply] {
    reply->deleteLater();
    if (pendingReplies_.value(id) == flight) finishStream(id, *flight);
  });
  status_->setText(tr("正在等待回复…"));
  if (kind != ReplyKind::Continue) keepCurrentTurn_ = alignCurrentTurn_ = true;
  redrawTranscript(false);
  updateControls();
}

void ChatWindow::readStream(const QString& id, ReplyStream& flight)
{
  if (!flight.reply->bytesAvailable()) return;
  const auto status = flight.reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
  const auto type = flight.reply->header(QNetworkRequest::ContentTypeHeader).toString().section(';', 0, 0).trimmed();
  if (status != 200 || type.compare("text/event-stream", Qt::CaseInsensitive) != 0) return;

  flight.parser.feed(flight.reply->readAll(), [this, &id, &flight](const QByteArray& event, const QByteArray& data) {
    if (flight.terminal) return;
    const bool visible = id == conversationId_;
    const auto document = QJsonDocument::fromJson(data);
    const auto payload = document.object();
    if (!document.isObject()) {
      flight.error = tr("服务器返回了无效的流式事件。");
      flight.terminal = true;
    } else if (event == "meta" && !flight.accepted) {
      flight.accepted = true;
      flight.assistantId = payload.value("assistant_message_id").toString();
      if (flight.assistantId.isEmpty()) flight.assistantId = flight.target;
      const auto userId = payload.value("user_message_id").toString();
      if (flight.kind == ReplyKind::Send) {
        flight.showPendingUser = std::none_of(flight.history.begin(), flight.history.end(), [&userId](const auto& value) {
          return value.toObject().value("id").toString() == userId;
        });
        if (visible && !flight.showPendingUser) redrawTranscript();
      } else if (flight.kind == ReplyKind::Continue) {
        if (!payload.value("snapshot").toBool() && !flight.history.isEmpty()) {
          const auto old = flight.history.last().toObject();
          flight.reasoning = old.value("reasoning").toString();
          flight.content = old.value("content").toString();
        }
        if (visible) redrawTranscript();
      }
    } else if (event == "delta" || event == "reasoning_delta") {
      const auto text = payload.value("text").toString();
      if (text.isEmpty()) return;
      const bool thinking = event == "reasoning_delta";
      auto& part = thinking ? flight.reasoning : flight.content;
      const bool first = part.isEmpty();
      part += text;
      if (visible) {
        if (thinking) {
          if (first) redrawTranscript();
          else transcript_->appendReasoningDelta(flight.assistantId, text);
        } else if (first && !flight.reasoning.isEmpty()) {
          redrawTranscript();
        } else {
          appendTranscript(MessageStyle::StreamReply, text, true, first, flight.assistantId);
        }
        if (!flight.stopping) status_->setText(thinking && flight.content.isEmpty() ? tr("正在思考…") : tr("正在生成…"));
      }
    } else if (event == "done" || event == "error") {
      flight.terminal = true;
      flight.truncated = payload.value("truncated").toBool();
      if (event == "error") flight.error = payload.value("error").toString(tr("生成失败。"));
    }
  });
  if (id == conversationId_) stopButton_->setEnabled(!flight.terminal && !flight.stopping);
}

void ChatWindow::finishStream(const QString& id, ReplyStream& flight)
{
  readStream(id, flight);
  auto finished = pendingReplies_.take(id);
  const bool visible = id == conversationId_;
  if (!flight.terminal && !flight.stopping) {
    const auto response = ChatApi::readResponse(flight.reply);
    if (response.sessionEnded()) {
      showLogin(tr("登录会话已失效，请重新登录。"));
      return;
    }
    flight.error = response.status == 200 ? tr("回复流已中断，正在查询已保存的消息。") : response.error;
  }
  if (flight.accepted) unconfirmedReplies_.remove(id);
  else if (flight.kind == ReplyKind::Send) {
    flight.showPendingUser = false;
    drafts_.insert(id, flight.pendingText);
    if (visible) composer_->setPlainText(flight.pendingText);
  }
  QString notice;
  if (flight.stopping && (!flight.terminal || !flight.error.isEmpty())) notice = tr("已停止接收回复。");
  else if (!flight.error.isEmpty()) notice = flight.error;
  else if (flight.truncated) notice = tr("回复已截断。");
  if (notice.isEmpty()) replyNotices_.remove(id);
  else replyNotices_.insert(id, notice);
  if (visible) {
    settledReply_ = std::move(finished);
    if (!flight.accepted) {
      if (flight.kind == ReplyKind::Send) keepCurrentTurn_ = alignCurrentTurn_ = false;
      redrawTranscript();
    }
    status_->setText(notice);
    loadConversation();
  }
  loadHistory();
  updateControls();
}

void ChatWindow::stopStream()
{
  const auto id = conversationId_;
  const auto flight = pendingReplies_.value(id);
  if (!flight || flight->terminal || flight->stopping) return;
  flight->stopping = true;
  status_->setText(tr("正在停止生成…"));
  updateControls();
  const auto stop = [this, id, flight] {
    if (pendingReplies_.value(id) == flight) flight->reply->abort();
  };
  const QJsonObject request{{"conversation_id", id}, {"request_id", flight->requestId}};
  receiveJson(api_.post("/api/chat/stop", request), [stop](const ApiResponse&) { stop(); });
  QTimer::singleShot(400, this, stop);
}
