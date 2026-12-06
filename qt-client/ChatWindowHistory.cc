#include "ChatWindow.hpp"

#include "ChatTranscript.hpp"
#include "ConversationList.hpp"

#include <QLabel>
#include <QLineEdit>
#include <QNetworkReply>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTimer>

#include <utility>

void ChatWindow::loadHistory(bool more)
{
  if (loadingHistory_) {
    reloadHistory_ = reloadHistory_ || !more;
    return;
  }
  if (more && historyCursor_.isEmpty()) return;
  loadingHistory_ = true;
  historyLoadFailed_ = false;
  updateControls();
  QUrlQuery query;
  query.addQueryItem("limit", "50");
  if (more) {
    for (const auto* key : {"before_updated_at", "before_id"}) query.addQueryItem(key, historyCursor_.value(key).toString());
  }
  receiveJson(api_.get("/api/conversations", query), [this, more](const ApiResponse& response) {
    loadingHistory_ = false;
    historyLoadFailed_ = !response.ok() && !response.sessionEnded();
    if (!reportError(response)) {
      const QSignalBlocker blocked(history_);
      const bool firstPage = !historyPaged_ && !more;
      for (const auto& value : response.data.value("items").toArray()) {
        const auto conversation = value.toObject();
        const auto id = conversation.value("id").toString();
        if (id.isEmpty() || forgottenConversations_.contains(id)) continue;
        auto* item = history_->upsert(id, conversation.value("title").toString(),
                                     conversation.value("updated_at").toInteger());
        if (id == conversationId_) history_->setCurrentItem(item);
      }
      history_->sortItems(Qt::DescendingOrder);
      if (firstPage || more) historyCursor_ = response.data.value("next").toObject();
      historyPaged_ = historyPaged_ || more;
    }
    updateControls();
    if (std::exchange(reloadHistory_, false)) loadHistory();
  });
}

void ChatWindow::newConversation()
{
  drafts_.remove(QString{});
  modelEdits_.remove(QString{});
  if (conversationId_.isEmpty()) composer_->clear();
  selectConversation({}, tr("新对话"));
  syncModelSelection();
}

void ChatWindow::renameConversation(const QString& id, const QString& title)
{
  if (id.isEmpty() || historyMutations_.contains(id)) return;
  const auto name = title.trimmed();
  const auto error = conversationTitleError(name);
  if (!error.isEmpty()) {
    status_->setText(error);
    return;
  }
  auto* item = history_->findConversation(id);
  if ((id == conversationId_ && name == title_->text()) || (item && item->text() == name)) return;

  status_->clear();
  historyMutations_.insert(id);
  receiveJson(api_.post("/api/conversation/rename", {{"conversation_id", id}, {"title", name}}),
              [this, id, name](const ApiResponse& response) {
    historyMutations_.remove(id);
    if (reportError(response)) return;
    if (auto* item = history_->findConversation(id)) item->setText(name);
    if (id == conversationId_) title_->setText(name);
    loadHistory();
  });
}

void ChatWindow::deleteConversation(const QString& id)
{
  if (id.isEmpty() || historyMutations_.contains(id)) return;
  historyMutations_.insert(id);
  receiveJson(api_.post("/api/conversation/delete", {{"conversation_id", id}}), [this, id](const ApiResponse& response) {
    historyMutations_.remove(id);
    if (response.status == 404 || !reportError(response)) {
      forgetConversation(id);
      loadHistory();
    }
  });
}

void ChatWindow::forgetConversation(const QString& id)
{
  forgottenConversations_.insert(id);
  if (const auto flight = pendingReplies_.take(id)) flight->reply->abort();
  unconfirmedReplies_.remove(id);
  replyNotices_.remove(id);
  drafts_.remove(id);
  modelEdits_.remove(id);
  {
    const QSignalBlocker blocked(history_);
    delete history_->findConversation(id);
  }
  if (conversationId_ == id) {
    composer_->clear();
    selectConversation({}, tr("新对话"));
    drafts_.remove(id);
  }
  updateControls();
}

void ChatWindow::startTitleEdit()
{
  if (loggingOut_ || !conversationReady_ || conversationId_.isEmpty() || !editingTitleId_.isEmpty() ||
      historyMutations_.contains(conversationId_)) return;
  editingTitleId_ = conversationId_;
  status_->clear();
  titleEdit_->setText(title_->text());
  title_->hide();
  titleEdit_->show();
  titleEdit_->setFocus();
  titleEdit_->selectAll();
  updateEmptyState();
}

void ChatWindow::submitTitleEdit(bool explicitSubmit)
{
  if (editingTitleId_.isEmpty()) return;
  const auto title = titleEdit_->text().trimmed();
  if (title.isEmpty() && !explicitSubmit) {
    status_->clear();
    finishTitleEdit(false);
    return;
  }
  const auto error = conversationTitleError(title);
  if (!error.isEmpty()) {
    status_->setText(error);
    if (!explicitSubmit) {
      QTimer::singleShot(0, titleEdit_, [this] { if (!editingTitleId_.isEmpty()) titleEdit_->setFocus(); });
    }
    return;
  }
  status_->clear();
  finishTitleEdit(true);
}

void ChatWindow::finishTitleEdit(bool save)
{
  const auto id = std::exchange(editingTitleId_, QString{});
  if (id.isEmpty()) return;
  titleEdit_->hide();
  title_->setVisible(!conversationId_.isEmpty());
  if (save) renameConversation(id, titleEdit_->text());
  updateEmptyState();
}

void ChatWindow::selectConversation(const QString& id, const QString& title)
{
  if (id != conversationId_) {
    if (conversationId_.isEmpty() || conversationReady_) drafts_.insert(conversationId_, composer_->toPlainText());
    finishTitleEdit(false);
    conversationId_ = id;
    ++conversationEpoch_;
    selectingReply_ = loadingConversation_ = conversationLoadFailed_ = serverGenerating_ = false;
    conversationPoll_->stop();
    settledReply_.reset();
    transcript_->resetRendering();
    const auto flight = pendingReplies_.value(id);
    keepCurrentTurn_ = alignCurrentTurn_ = bool(flight);
    conversationReady_ = id.isEmpty() || bool(flight);
    if (flight) messages_ = flight->history;
    else messages_.reset();
    redrawTranscript();
    syncModelSelection();
    composer_->setPlainText(drafts_.value(id));
  }
  title_->setText(title);
  const auto flight = pendingReplies_.value(id);
  status_->setText(flight ? tr("正在生成…") : replyNotices_.value(id));
  if (id.isEmpty()) {
    const QSignalBlocker blocked(history_);
    history_->setCurrentItem(nullptr);
  } else if (!flight) {
    loadConversation();
  }
  updateControls();
  if (!composer_->isReadOnly()) composer_->setFocus();
}

void ChatWindow::loadConversation()
{
  if (loadingConversation_ || selectingReply_ || conversationId_.isEmpty() || pendingReplies_.contains(conversationId_)) return;
  loadingConversation_ = true;
  conversationLoadFailed_ = false;
  updateControls();

  QUrlQuery query;
  query.addQueryItem("id", conversationId_);
  const auto epoch = conversationEpoch_;
  receiveJson(api_.get("/api/conversation", query), [this, epoch](const ApiResponse& response) {
    if (epoch != conversationEpoch_) return;
    loadingConversation_ = false;
    const bool initial = !conversationReady_;
    if (response.status == 404) {
      forgetConversation(conversationId_);
      status_->setText(tr("对话不存在或已删除。"));
      return;
    }
    if (!reportError(response)) {
      applyConversation(response.data);
      if (initial && !keepCurrentTurn_) transcript_->verticalScrollBar()->setValue(transcript_->verticalScrollBar()->maximum());
    } else if (!response.sessionEnded()) {
      conversationLoadFailed_ = true;
    }
    if (serverGenerating_) conversationPoll_->start();
    updateControls();
  });
}

void ChatWindow::applyConversation(const QJsonObject& view, bool restoreModel)
{
  const auto conversation = view.value("conversation").toObject();
  conversationReady_ = true;
  serverGenerating_ = !conversation.value("active_message_id").toString().isEmpty();
  if (serverGenerating_ && !keepCurrentTurn_) keepCurrentTurn_ = alignCurrentTurn_ = true;
  const auto title = conversation.value("title").toString();
  title_->setText(title);
  if (!forgottenConversations_.contains(conversationId_)) {
    const QSignalBlocker blocked(history_);
    history_->setCurrentItem(history_->upsert(conversationId_, title, conversation.value("updated_at").toInteger()));
    history_->sortItems(Qt::DescendingOrder);
  }
  if (restoreModel) modelEdits_.remove(conversationId_);
  renderMessages(view.value("messages").toArray());
  syncModelSelection();
  if (serverGenerating_ && status_->text().isEmpty()) status_->setText(tr("此对话正在生成…"));
  if (!serverGenerating_ && status_->text() == tr("此对话正在生成…")) status_->clear();
}
