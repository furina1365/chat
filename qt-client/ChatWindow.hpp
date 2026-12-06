#pragma once

#include "ChatApi.hpp"
#include "ClientConfig.hpp"
#include "ModelPicker.hpp"
#include "SseReader.hpp"

#include <QHash>
#include <QJsonArray>
#include <QMainWindow>
#include <QPointer>
#include <QSet>

#include <functional>
#include <memory>
#include <optional>

class AccountDialog;
class AccountMenu;
class ConversationList;
enum class AccountAction;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QStackedWidget;
class ChatTranscript;
class QTimer;
class QVBoxLayout;

class ChatWindow : public QMainWindow {
public:
  explicit ChatWindow(ClientConfig config);

private:
  void buildLoginPage();
  void buildChatPage();
  void updateControls();
  void updateEmptyState();
  void setDarkTheme(bool dark);
  void login();
  void logout();
  void setAccountUser(const QJsonObject& user);
  void loadTokenUsage();
  void openAccount(AccountAction action);
  void showLogin(const QString& message);
  void signedIn(const QJsonObject& session);
  void receiveJson(QNetworkReply* reply, std::function<void(const ApiResponse&)> onResponse);
  bool reportError(const ApiResponse& response);

  void loadModels();
  void syncModelSelection();
  void loadHistory(bool more = false);
  void newConversation();
  void renameConversation(const QString& id, const QString& title);
  void deleteConversation(const QString& id);
  void forgetConversation(const QString& id);
  void startTitleEdit();
  void submitTitleEdit(bool explicitSubmit);
  void finishTitleEdit(bool save);
  void selectConversation(const QString& id, const QString& title);
  void loadConversation();
  void applyConversation(const QJsonObject& view, bool restoreModel = false);
  void renderMessages(const QJsonArray& messages);
  void redrawTranscript(bool follow = true);
  void handleTranscriptLink(const QUrl& link);
  void toggleReasoning(const QString& id);
  void appendReplyActions(const QJsonObject& message, bool last, bool busy);
  void selectReply(const QString& id);
  void requestReplyAction(bool continuing);
  bool conversationBusy() const;
  bool validateContext(const QString& prompt = {}, bool replaceReply = false);
  enum class MessageStyle { User, Assistant, StreamReply, Thinking, Reasoning, InterruptedThinking, Status };
  enum class ReplyKind { Send, Regenerate, Continue };
  struct ReplyStream {
    ReplyKind kind = ReplyKind::Send;
    QNetworkReply* reply = nullptr;
    QString requestId;
    QString pendingText;
    QString target;
    QString assistantId;
    QString reasoning;
    QString content;
    QString error;
    SseReader parser;
    QJsonArray history;
    bool accepted = false;
    bool terminal = false;
    bool truncated = false;
    bool showPendingUser = false;
    bool stopping = false;
  };
  struct UnconfirmedReply {
    QJsonObject request;
    QString id;
  };
  void appendTranscript(MessageStyle style, const QString& text, bool follow,
                        bool newSection = true, const QString& reasoningId = {});
  static constexpr int kMaxPromptLength = 20'000;

  void sendMessage();
  void retryChat();
  bool unansweredQuestion() const;
  void beginStream(ReplyKind kind, QJsonObject fields, const ModelChoice& model = {}, const QString& target = {});
  void readStream(const QString& id, ReplyStream& flight);
  void finishStream(const QString& id, ReplyStream& flight);
  void stopStream();

  const ClientConfig config_;
  ChatApi api_;
  quint64 sessionEpoch_ = 0;
  bool authenticating_ = false;
  bool loggingOut_ = false;

  QStackedWidget* pages_ = nullptr;
  QLineEdit* identifierField_ = nullptr;
  QLineEdit* passwordField_ = nullptr;
  QPushButton* loginButton_ = nullptr;
  QLabel* loginStatus_ = nullptr;
  QPushButton* loginThemeButton_ = nullptr;

  ConversationList* history_ = nullptr;
  QLabel* historyEmpty_ = nullptr;
  QPushButton* newButton_ = nullptr;
  QPushButton* historyRetry_ = nullptr;
  QPushButton* modelRetry_ = nullptr;
  QPushButton* conversationRetry_ = nullptr;
  QPushButton* moreButton_ = nullptr;
  AccountMenu* account_ = nullptr;
  QPointer<AccountDialog> accountDialog_;
  QJsonObject accountUser_;
  QLabel* title_ = nullptr;
  QLineEdit* titleEdit_ = nullptr;
  QPushButton* chatThemeButton_ = nullptr;
  QStackedWidget* messagePages_ = nullptr;
  QVBoxLayout* chatBody_ = nullptr;
  QWidget* emptyMark_ = nullptr;
  QLabel* emptyTitle_ = nullptr;
  QLabel* emptyHint_ = nullptr;
  ChatTranscript* transcript_ = nullptr;
  ModelPicker* models_ = nullptr;
  QPlainTextEdit* composer_ = nullptr;
  QLabel* promptLimit_ = nullptr;
  QPushButton* sendButton_ = nullptr;
  QPushButton* stopButton_ = nullptr;
  QLabel* status_ = nullptr;
  QPushButton* chatRetry_ = nullptr;
  QTimer* conversationPoll_ = nullptr;
  bool darkTheme_ = false;

  QJsonObject historyCursor_;
  QString conversationId_;
  quint64 conversationEpoch_ = 0;
  std::optional<QJsonArray> messages_;
  QHash<QString, std::shared_ptr<ReplyStream>> pendingReplies_;
  std::shared_ptr<ReplyStream> settledReply_;
  QHash<QString, UnconfirmedReply> unconfirmedReplies_;
  QHash<QString, QString> replyNotices_;
  QSet<QString> historyMutations_;
  QSet<QString> forgottenConversations_;
  QHash<QString, int> messagePositions_;
  int latestQuestionPosition_ = -1;
  QString editingTitleId_;
  QSet<QString> expandedReasoning_;
  QHash<QString, QString> drafts_;
  QHash<QString, ModelChoice> modelEdits_;
  bool loadingModels_ = false;
  bool loadingTokenUsage_ = false;
  bool modelLoadFailed_ = false;
  bool historyLoadFailed_ = false;
  bool loadingHistory_ = false;
  bool historyPaged_ = false;
  bool reloadHistory_ = false;
  bool loadingConversation_ = false;
  bool conversationLoadFailed_ = false;
  bool selectingReply_ = false;
  bool conversationReady_ = true;
  bool serverGenerating_ = false;
  bool creatingConversation_ = false;
  bool keepCurrentTurn_ = false;
  bool alignCurrentTurn_ = false;
};
