#include "ChatWindow.hpp"
#include "AccountDialog.hpp"
#include "ChatTheme.hpp"
#include "ChatTranscript.hpp"
#include "ConversationList.hpp"

#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkReply>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTextBlock>
#include <QTimer>

#include <algorithm>
#include <utility>

void ChatWindow::receiveJson(QNetworkReply* reply, std::function<void(const ApiResponse&)> onResponse)
{
  const auto epoch = sessionEpoch_;
  connect(reply, &QNetworkReply::finished, this, [this, reply, epoch, onResponse = std::move(onResponse)] {
    reply->deleteLater();
    if (epoch == sessionEpoch_) onResponse(ChatApi::readResponse(reply));
  });
}

void ChatWindow::login()
{
  if (authenticating_ || !config_.error.isEmpty()) return;
  if (identifierField_->text().trimmed().isEmpty() || passwordField_->text().isEmpty()) {
    loginStatus_->setText(tr("请输入用户名或邮箱和密码。"));
    return;
  }

  authenticating_ = true;
  updateControls();
  loginStatus_->setText(tr("正在连接服务器…"));
  api_.reset(config_.server);
  receiveJson(api_.get("/api/auth/config"), [this](const ApiResponse& config) {
    const bool turnstile = config.data.value("turnstile").toObject().value("enabled").toBool();
    if (!config.ok() || turnstile) {
      showLogin(turnstile ? tr("此服务器要求 Turnstile 验证，请使用网页版登录。") : config.error);
      return;
    }

    const QJsonObject credentials{{"identifier", identifierField_->text().trimmed()},
                                  {"password", passwordField_->text()}};
    receiveJson(api_.post("/api/auth/login", credentials), [this](const ApiResponse& response) {
      if (response.ok()) {
        signedIn(response.data);
      } else if (response.status == 0 || response.data.value("code") == "outcome_unknown") {
        receiveJson(api_.get("/api/auth/me"), [this, error = response.error](const ApiResponse& session) {
          if (session.ok()) signedIn(session.data);
          else showLogin(error);
        });
      } else {
        showLogin(response.error);
      }
    });
  });
}

void ChatWindow::signedIn(const QJsonObject& session)
{
  const auto sessionId = session.value("session_id").toString();
  const auto username = session.value("user").toObject().value("username").toString();
  if (sessionId.isEmpty() || username.isEmpty()) {
    showLogin(tr("服务器返回了无效的登录会话。"));
    return;
  }
  api_.setSessionId(sessionId);
  authenticating_ = false;
  passwordField_->clear();
  setAccountUser(session.value("user").toObject());
  pages_->setCurrentIndex(1);
  composer_->setFocus();
  status_->clear();
  loadModels();
  loadHistory();
}

void ChatWindow::showLogin(const QString& message)
{
  ++sessionEpoch_;
  if (accountDialog_) accountDialog_->done(QDialog::Rejected);
  accountDialog_.clear();
  account_->closeMenu();
  setAccountUser({});
  pendingReplies_.clear();
  api_.reset();
  settledReply_.reset();
  unconfirmedReplies_.clear();
  replyNotices_.clear();
  historyMutations_.clear();
  forgottenConversations_.clear();
  finishTitleEdit(false);
  authenticating_ = loggingOut_ = false;
  loadingModels_ = loadingHistory_ = loadingConversation_ = creatingConversation_ = serverGenerating_ = false;
  loadingTokenUsage_ = modelLoadFailed_ = historyLoadFailed_ = conversationLoadFailed_ = false;
  historyPaged_ = reloadHistory_ = selectingReply_ = false;
  keepCurrentTurn_ = alignCurrentTurn_ = false;
  conversationReady_ = true;
  conversationPoll_->stop();
  conversationId_.clear();
  historyCursor_ = {};
  messages_.reset();
  expandedReasoning_.clear();
  drafts_.clear();
  modelEdits_.clear();
  history_->clear();
  models_->setModels({});
  transcript_->resetRendering();
  transcript_->clear();
  composer_->clear();
  title_->setText(tr("新对话"));
  loginStatus_->setText(message);
  passwordField_->clear();
  pages_->setCurrentIndex(0);
  updateControls();
  passwordField_->setFocus();
}

void ChatWindow::logout()
{
  loggingOut_ = true;
  updateControls();
  receiveJson(api_.post("/api/auth/logout", {}), [this](const ApiResponse& response) {
    loggingOut_ = false;
    if (response.ok() || response.sessionEnded()) showLogin(tr("已退出当前设备。"));
    else {
      status_->setText(response.error);
      updateControls();
    }
  });
}

void ChatWindow::setAccountUser(const QJsonObject& user)
{
  const auto username = user.value("username").toString();
  if (!username.isEmpty() && identifierField_->text().compare(accountUser_.value("username").toString(),
                                                              Qt::CaseInsensitive) == 0) {
    identifierField_->setText(username);
  }
  accountUser_ = user;
  account_->setUsername(username);
}

void ChatWindow::loadTokenUsage()
{
  if (loadingTokenUsage_) return;
  loadingTokenUsage_ = true;
  receiveJson(api_.get("/api/token-usage"), [this](const ApiResponse& response) {
    loadingTokenUsage_ = false;
    if (response.ok()) account_->setUsage(response.data);
    else if (response.sessionEnded()) showLogin(tr("登录会话已失效，请重新登录。"));
    else account_->setUsageUnavailable();
  });
}

void ChatWindow::openAccount(AccountAction action)
{
  if (action == AccountAction::Logout) {
    logout();
    return;
  }
  if (accountDialog_) return;
  auto* dialog = new AccountDialog(action, api_, accountUser_, this);
  accountDialog_ = dialog;
  connect(dialog, &AccountDialog::userChanged, this, &ChatWindow::setAccountUser);
  connect(dialog, &AccountDialog::sessionClosed, this, &ChatWindow::showLogin);
  dialog->open();
}

bool ChatWindow::reportError(const ApiResponse& response)
{
  if (response.ok()) return false;
  if (response.sessionEnded()) showLogin(tr("登录会话已失效，请重新登录。"));
  else status_->setText(response.error);
  return true;
}

void ChatWindow::loadModels()
{
  if (loadingModels_) return;
  loadingModels_ = true;
  modelLoadFailed_ = false;
  updateControls();
  receiveJson(api_.get("/api/models"), [this](const ApiResponse& response) {
    loadingModels_ = false;
    if (reportError(response)) {
      modelLoadFailed_ = !response.sessionEnded();
      updateControls();
      return;
    }
    models_->setModels(response.data.value("models").toArray());
    syncModelSelection();
    modelLoadFailed_ = !models_->hasModels();
    if (modelLoadFailed_) status_->setText(tr("服务器没有可用模型。"));
    updateControls();
  });
}

void ChatWindow::syncModelSelection()
{
  auto edit = modelEdits_.constFind(conversationId_);
  if (edit != modelEdits_.cend()) {
    models_->setSelection(edit.value());
    return;
  }
  ModelChoice choice;
  if (messages_) {
    for (qsizetype i = messages_->size(); i > 0; --i) {
      const auto message = messages_->at(i - 1).toObject();
      const auto provider = message.value("provider").toString();
      const auto model = message.value("model").toString();
      if (message.value("role") == "assistant" && !provider.isEmpty() && !model.isEmpty()) {
        choice = {provider, model, message.value("reasoning_effort").toString()};
        break;
      }
    }
  }
  models_->setSelection(choice);
}

void ChatWindow::renderMessages(const QJsonArray& messages)
{
  messages_ = messages;
  settledReply_.reset();
  redrawTranscript();
}

void ChatWindow::redrawTranscript(bool follow)
{
  auto* scroll = transcript_->verticalScrollBar();
  const auto position = scroll->value();
  const bool atEnd = position >= scroll->maximum() - 12;
  const QSignalBlocker blocked(transcript_);
  transcript_->clear();
  messagePositions_.clear();
  latestQuestionPosition_ = -1;
  auto flight = pendingReplies_.value(conversationId_);
  if (!flight) flight = settledReply_;
  const bool busy = flight || serverGenerating_ || selectingReply_;
  if (messages_) {
    for (qsizetype i = 0; i < messages_->size(); ++i) {
      const auto message = messages_->at(i).toObject();
      const auto id = message.value("id").toString();
      if (flight && flight->kind == ReplyKind::Continue && flight->accepted && id == flight->target) continue;

      QTextCursor start(transcript_->document());
      start.movePosition(QTextCursor::End);
      if (!id.isEmpty()) messagePositions_.insert(id, start.position());
      const auto content = message.value("content").toString();
      if (message.value("role") == "user") {
        appendTranscript(MessageStyle::User, content, false);
        continue;
      }
      const auto reasoningStyle = !content.trimmed().isEmpty() ? MessageStyle::Reasoning
          : message.value("state") == "generating" ? MessageStyle::Thinking
          : message.value("interrupted").toBool() ? MessageStyle::InterruptedThinking : MessageStyle::Reasoning;
      appendTranscript(reasoningStyle, message.value("reasoning").toString(), false, true, id);
      if (!content.trimmed().isEmpty()) {
        appendTranscript(MessageStyle::Assistant, content, false, true, id);
      } else if (message.value("state") == "completed" && message.value("finish_reason") == "refusal") {
        appendTranscript(MessageStyle::Assistant, tr("模型拒绝回答此问题。"), false);
      }
      auto note = message.value("error").toString();
      if (note.isEmpty() && message.value("state") != "generating") {
        if (message.value("interrupted").toBool()) note = tr("生成已中断，以上是已收到的内容。");
        else if (message.value("truncated").toBool()) note = tr("回复达到长度限制。");
      }
      appendTranscript(MessageStyle::Status, note, false);
      appendReplyActions(message, i == messages_->size() - 1, busy);
    }
  }
  if (flight) {
    if (flight->showPendingUser) appendTranscript(MessageStyle::User, flight->pendingText.trimmed(), false);
    const auto style = flight->content.isEmpty() && !flight->terminal && !flight->stopping
        ? MessageStyle::Thinking : MessageStyle::Reasoning;
    appendTranscript(style, flight->reasoning, false, true, flight->assistantId);
    appendTranscript(MessageStyle::StreamReply, flight->content, false, true, flight->assistantId);
  }
  updateEmptyState();
  if (keepCurrentTurn_ && latestQuestionPosition_ >= 0) {
    const bool align = std::exchange(alignCurrentTurn_, false);
    transcript_->setTurnAnchor(latestQuestionPosition_, align);
    if (!align) scroll->setValue(position);
  } else {
    scroll->setValue(follow && atEnd ? scroll->maximum() : position);
  }
}

void ChatWindow::appendReplyActions(const QJsonObject& message, bool last, bool busy)
{
  const auto id = message.value("id").toString();
  if (id.isEmpty()) return;
  QTextCursor cursor(transcript_->document());
  cursor.movePosition(QTextCursor::End);
  bool started = false;
  const auto& theme = chatTheme(darkTheme_);
  using Icon = ChatTranscript::ReplyIcon;
  const auto add = [&](const QString& text, const QString& href = {}, std::optional<Icon> icon = std::nullopt) {
    QTextCharFormat format;
    format.setForeground(QColor(href.isEmpty() ? theme.muted : theme.secondary));
    format.setFontPointSize(9);
    format.setToolTip(text);
    if (!href.isEmpty()) {
      format.setAnchor(true);
      format.setAnchorHref(href);
    }
    if (!started) {
      QTextBlockFormat row;
      row.setTopMargin(5);
      row.setBottomMargin(5);
      if (cursor.block().text().isEmpty()) cursor.setBlockFormat(row);
      else cursor.insertBlock(row);
      started = true;
    } else {
      cursor.insertText(QStringLiteral(" "), QTextCharFormat{});
    }
    if (icon) transcript_->insertReplyIcon(cursor, *icon, format);
    else cursor.insertText(text, format);
  };

  const bool hasContent = !message.value("content").toString().trimmed().isEmpty();
  if (hasContent) add(tr("复制回复"), "chat-copy:" + id, Icon::Copy);
  if (last && !busy) {
    if (!message.value("continue_from").toString().isEmpty()) add(tr("继续生成"), "chat-continue:" + id);
    if (hasContent || message.value("state") == "completed") {
      add(tr("重新生成这条回复"), "chat-regenerate:" + id, Icon::Regenerate);
    } else {
      add(tr("重新生成"), "chat-regenerate:" + id);
    }
  }
  const auto versions = message.value("versions").toObject();
  if (versions.value("total").toInt() > 1) {
    const auto previous = versions.value("previous_id").toString();
    const auto next = versions.value("next_id").toString();
    add(tr("上一版回复"), busy || previous.isEmpty() ? QString{} : "chat-version:" + id + "/" + previous, Icon::Previous);
    add(QStringLiteral("%1/%2").arg(versions.value("index").toInt()).arg(versions.value("total").toInt()));
    add(tr("下一版回复"), busy || next.isEmpty() ? QString{} : "chat-version:" + id + "/" + next, Icon::Next);
  }
}

void ChatWindow::handleTranscriptLink(const QUrl& link)
{
  const auto scheme = link.scheme();
  const auto id = link.path();
  if (scheme == "chat-code") {
    if (transcript_->copyCode(id)) status_->setText(tr("已复制代码。"));
    return;
  }
  if (scheme == "chat-artifact") {
    transcript_->toggleArtifact(id);
    return;
  }
  if (scheme == "http" || scheme == "https" || scheme == "mailto") {
    QDesktopServices::openUrl(link);
    return;
  }
  if (!messages_) return;
  if (scheme == "chat-copy") {
    for (const auto& value : *messages_) {
      const auto message = value.toObject();
      if (message.value("role") == "assistant" && message.value("id").toString() == id) {
        QApplication::clipboard()->setText(message.value("content").toString());
        status_->setText(tr("已复制回复。"));
        return;
      }
    }
  }
  if (scheme == "chat-version") {
    selectReply(id);
    return;
  }
  if (!messages_->isEmpty() && messages_->last().toObject().value("id").toString() == id &&
      (scheme == "chat-continue" || scheme == "chat-regenerate")) {
    requestReplyAction(scheme == "chat-continue");
  }
}

void ChatWindow::toggleReasoning(const QString& id)
{
  if (id.isEmpty()) return;
  auto flight = pendingReplies_.value(conversationId_);
  if (!flight) flight = settledReply_;
  const bool live = flight && flight->assistantId == id && !flight->reasoning.isEmpty();
  const bool saved = messages_ && std::any_of(messages_->begin(), messages_->end(), [&id](const QJsonValue& value) {
    const auto message = value.toObject();
    return message.value("id").toString() == id && !message.value("reasoning").toString().isEmpty();
  });
  if (!live && !saved) return;
  if (!expandedReasoning_.remove(id)) expandedReasoning_.insert(id);
  redrawTranscript(false);
}

void ChatWindow::appendTranscript(MessageStyle style, const QString& text, bool follow,
                                  bool newSection, const QString& reasoningId)
{
  if (text.isEmpty()) return;
  auto* scroll = transcript_->verticalScrollBar();
  const auto position = scroll->value();
  const bool atEnd = position >= scroll->maximum() - 12;
  QTextCursor cursor(transcript_->document());
  cursor.movePosition(QTextCursor::End);
  const auto& theme = chatTheme(darkTheme_);
  const bool reasoning = style == MessageStyle::Reasoning || style == MessageStyle::Thinking ||
                         style == MessageStyle::InterruptedThinking;
  QTextCharFormat prose;
  prose.setForeground(QColor(style == MessageStyle::Status ? theme.secondary : theme.text));
  if (style == MessageStyle::User) {
    latestQuestionPosition_ = transcript_->insertUserMessage(cursor, text, prose);
    scroll->setValue(follow && atEnd ? scroll->maximum() : position);
    return;
  }

  if (reasoning) {
    const auto heading = style == MessageStyle::Thinking ? tr("正在思考…")
        : style == MessageStyle::InterruptedThinking ? tr("思考已中断") : tr("思考过程");
    transcript_->insertReasoning(cursor, reasoningId, heading, text, expandedReasoning_.contains(reasoningId),
                                 style == MessageStyle::Thinking);
    scroll->setValue(position);
    return;
  }

  if (newSection) {
    QTextBlockFormat body;
    body.setTopMargin(cursor.atStart() ? 0 : 18);
    body.setLineHeight(24.4, QTextBlockFormat::MinimumHeight);
    if (cursor.block().text().isEmpty()) cursor.setBlockFormat(body);
    else cursor.insertBlock(body, prose);
  }
  if (style == MessageStyle::StreamReply) {
    if (newSection) transcript_->beginLiveMarkdown(cursor, text, reasoningId);
    else transcript_->appendLiveMarkdown(text);
    return;
  }
  if (style == MessageStyle::Assistant) {
    transcript_->insertAssistantMarkdown(cursor, text, reasoningId);
  } else {
    cursor.insertText(text, prose);
  }
  if (follow && keepCurrentTurn_) {
    scroll->setValue(position);
    transcript_->setTurnAnchor(latestQuestionPosition_);
  } else {
    scroll->setValue(follow && atEnd ? scroll->maximum() : position);
  }
}
