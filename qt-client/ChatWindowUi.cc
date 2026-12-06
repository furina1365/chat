#include "ChatWindow.hpp"
#include "AccountMenu.hpp"
#include "ChatTheme.hpp"
#include "ChatTranscript.hpp"
#include "ConversationList.hpp"

#include <QApplication>
#include <QDesktopServices>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QSettings>
#include <QShortcut>
#include <QSplitter>
#include <QStackedWidget>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>

#include <utility>

namespace {

class BrandMark : public QWidget {
public:
  explicit BrandMark(int size) { setFixedSize(size, size); }

protected:
  void paintEvent(QPaintEvent*) override
  {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(width() / 32.0, height() / 32.0);
    QPainterPath mark;
    mark.addEllipse(QRectF(2.5, 2.5, 27, 27));
    mark.addEllipse(QRectF(12.1, 6.9, 13.4, 13.4));
    const auto& theme = chatTheme(window()->property("darkTheme").toBool());
    painter.fillPath(mark, QColor(theme.accent));
  }
};

class HeaderButton : public QPushButton {
public:
  enum Icon { Theme, Sidebar };

  explicit HeaderButton(Icon icon) : icon_(icon)
  {
    setFixedSize(30, 30);
    setCheckable(icon == Theme);
  }

protected:
  void paintEvent(QPaintEvent* event) override
  {
    QPushButton::paintEvent(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.translate(width() / 2.0, height() / 2.0);
    const auto color = palette().color(QPalette::ButtonText);
    painter.setPen(QPen(color, 1.15, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    if (icon_ == Sidebar) {
      painter.drawRoundedRect(QRectF(-6, -5, 12, 10), 1.3, 1.3);
      painter.drawLine(QPointF(-2, -5), QPointF(-2, 5));
    } else if (isChecked()) {
      painter.drawEllipse(QPointF(), 3, 3);
      for (int i = 0; i < 8; ++i) {
        painter.drawLine(QPointF(0, 4.7), QPointF(0, 6.6));
        painter.rotate(45);
      }
    } else {
      QPainterPath moon;
      moon.addEllipse(QPointF(), 6.2, 6.2);
      QPainterPath cutout;
      cutout.addEllipse(QPointF(3, -3), 5.2, 5.2);
      painter.drawPath(moon.subtracted(cutout));
    }
  }

private:
  const Icon icon_;
};

class ConversationTitle : public QLabel {
public:
  explicit ConversationTitle(std::function<void()> rename, const QString& title)
      : QLabel(title), rename_(std::move(rename))
  {
    setFocusPolicy(Qt::TabFocus);
  }

protected:
  void mouseDoubleClickEvent(QMouseEvent* event) override
  {
    if (event->button() == Qt::LeftButton) rename_();
  }

  void keyPressEvent(QKeyEvent* event) override
  {
    if (event->key() == Qt::Key_F2 || event->key() == Qt::Key_Return) rename_();
    else QLabel::keyPressEvent(event);
  }

private:
  std::function<void()> rename_;
};

class ConversationTitleEditor : public QLineEdit {
public:
  explicit ConversationTitleEditor(std::function<void()> commitOnBlur) : commitOnBlur_(std::move(commitOnBlur))
  {
    setFixedHeight(28);
    setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    connect(this, &QLineEdit::textChanged, this, [this] { updateGeometry(); });
  }

  QSize sizeHint() const override
  {
    // Allow room for the 8 px padding on each side, the border, and the caret.
    return {qBound(64, fontMetrics().horizontalAdvance(displayText()) + 20, 320), 28};
  }

  QSize minimumSizeHint() const override { return {64, 28}; }

protected:
  void focusOutEvent(QFocusEvent* event) override
  {
    QLineEdit::focusOutEvent(event);
    commitOnBlur_();
  }

private:
  std::function<void()> commitOnBlur_;
};

class ChatComposer : public QPlainTextEdit {
public:
  void setSendButton(QPushButton* send) { send_ = send; }

protected:
  void inputMethodEvent(QInputMethodEvent* event) override
  {
    composing_ = !event->preeditString().isEmpty();
    QPlainTextEdit::inputMethodEvent(event);
  }

  void keyPressEvent(QKeyEvent* event) override
  {
    const auto modifiers = event->modifiers() & ~Qt::KeypadModifier;
    if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) &&
        (modifiers == Qt::NoModifier || modifiers == Qt::ControlModifier)) {
      if (!composing_ && send_ && !event->isAutoRepeat()) send_->click();
      event->accept();
      return;
    }
    QPlainTextEdit::keyPressEvent(event);
  }

private:
  QPushButton* send_ = nullptr;
  bool composing_ = false;
};

}  // namespace

ChatWindow::ChatWindow(ClientConfig config) : config_(std::move(config))
{
  setWindowTitle(tr("Chat"));
  resize(1140, 780);
  setMinimumSize(620, 460);

  pages_ = new QStackedWidget;
  setCentralWidget(pages_);
  buildLoginPage();
  buildChatPage();
  conversationPoll_ = new QTimer(this);
  conversationPoll_->setSingleShot(true);
  conversationPoll_->setInterval(1500);
  connect(conversationPoll_, &QTimer::timeout, this, &ChatWindow::loadConversation);
  setDarkTheme(QSettings().value("appearance/dark", false).toBool());
  identifierField_->setFocus();
  updateControls();
}

void ChatWindow::buildLoginPage()
{
  auto* page = new QWidget;
  page->setObjectName("loginPage");
  auto* outer = new QVBoxLayout(page);
  outer->setContentsMargins(26, 26, 26, 26);
  auto* top = new QHBoxLayout;
  top->setSpacing(6);
  top->addWidget(new BrandMark(22));
  auto* brand = new QLabel(tr("Chat"));
  brand->setObjectName("loginBrand");
  top->addWidget(brand, 1);
  loginThemeButton_ = new HeaderButton(HeaderButton::Theme);
  loginThemeButton_->setObjectName("loginThemeButton");
  top->addWidget(loginThemeButton_);
  connect(loginThemeButton_, &QPushButton::clicked, this, &ChatWindow::setDarkTheme);
  outer->addLayout(top);
  outer->addStretch();

  auto* panel = new QFrame;
  panel->setObjectName("loginCard");
  panel->setFixedWidth(392);
  auto* form = new QVBoxLayout(panel);
  form->setContentsMargins(22, 22, 22, 20);
  form->setSpacing(7);

  auto* title = new QLabel(tr("欢迎回来"));
  title->setObjectName("loginTitle");
  form->addWidget(title);
  form->addSpacing(12);

  identifierField_ = new QLineEdit;
  identifierField_->setObjectName("identifier");
  identifierField_->setMinimumHeight(36);
  auto* identifierLabel = new QLabel(tr("用户名或邮箱"));
  identifierLabel->setBuddy(identifierField_);
  form->addWidget(identifierLabel);
  form->addWidget(identifierField_);
  form->addSpacing(8);

  passwordField_ = new QLineEdit;
  passwordField_->setObjectName("password");
  passwordField_->setEchoMode(QLineEdit::Password);
  passwordField_->setMinimumHeight(36);
  auto* passwordLabel = new QLabel(tr("密码"));
  passwordLabel->setBuddy(passwordField_);
  form->addWidget(passwordLabel);
  form->addWidget(passwordField_);
  form->addSpacing(12);

  loginButton_ = new QPushButton(tr("登录"));
  loginButton_->setObjectName("loginButton");
  loginButton_->setProperty("variant", "primary");
  loginButton_->setMinimumHeight(36);
  form->addWidget(loginButton_);
  loginStatus_ = new QLabel(config_.error);
  loginStatus_->setObjectName("loginStatus");
  loginStatus_->setWordWrap(true);
  loginStatus_->setTextFormat(Qt::PlainText);
  form->addWidget(loginStatus_);

  if (!config_.error.isEmpty() && !config_.path.isEmpty()) {
    auto* openConfig = new QPushButton(tr("打开配置文件"));
    openConfig->setToolTip(config_.path);
    form->addWidget(openConfig, 0, Qt::AlignRight);
    connect(openConfig, &QPushButton::clicked, this, [this] {
      const QFileInfo info(config_.path);
      const auto target = info.isFile() ? info.absoluteFilePath() : info.absolutePath();
      if (!QDesktopServices::openUrl(QUrl::fromLocalFile(target))) {
        loginStatus_->setText(tr("请在编辑器中打开 %1").arg(config_.path));
      }
    });
  }

  auto* centered = new QHBoxLayout;
  centered->addStretch();
  centered->addWidget(panel);
  centered->addStretch();
  outer->addLayout(centered);
  outer->addStretch();
  pages_->addWidget(page);

  connect(loginButton_, &QPushButton::clicked, this, &ChatWindow::login);
  connect(identifierField_, &QLineEdit::returnPressed, passwordField_, qOverload<>(&QLineEdit::setFocus));
  connect(passwordField_, &QLineEdit::returnPressed, this, &ChatWindow::login);
}

void ChatWindow::buildChatPage()
{
  auto* page = new QSplitter;
  page->setObjectName("chatPage");
  page->setChildrenCollapsible(false);
  page->setHandleWidth(1);
  auto* sidebar = new QWidget;
  sidebar->setObjectName("historySidebar");
  sidebar->setMinimumWidth(215);
  auto* side = new QVBoxLayout(sidebar);
  side->setContentsMargins(9, 0, 9, 10);
  side->setSpacing(5);

  auto* brandRow = new QHBoxLayout;
  brandRow->setContentsMargins(5, 0, 4, 0);
  brandRow->setSpacing(6);
  brandRow->addWidget(new BrandMark(22));
  auto* brand = new QLabel(tr("Chat"));
  brand->setObjectName("sidebarBrand");
  brand->setMinimumHeight(47);
  brandRow->addWidget(brand, 1);
  auto* closeSidebar = new HeaderButton(HeaderButton::Sidebar);
  closeSidebar->setObjectName("closeSidebar");
  closeSidebar->setAccessibleName(tr("收起侧栏"));
  closeSidebar->setToolTip(tr("收起侧栏"));
  brandRow->addWidget(closeSidebar);
  side->addLayout(brandRow);

  newButton_ = new QPushButton(tr("+  新对话"));
  newButton_->setObjectName("newConversation");
  newButton_->setAccessibleName(tr("新建对话"));
  newButton_->setMinimumHeight(34);
  side->addWidget(newButton_);
  side->addSpacing(5);
  auto* historyHeader = new QHBoxLayout;
  historyHeader->setContentsMargins(7, 0, 0, 0);
  auto* historyLabel = new QLabel(tr("最近对话"));
  historyLabel->setObjectName("historyLabel");
  historyHeader->addWidget(historyLabel, 1);
  side->addLayout(historyHeader);
  historyEmpty_ = new QLabel(tr("还没有对话"));
  historyEmpty_->setObjectName("historyLabel");
  historyEmpty_->setContentsMargins(7, 2, 0, 2);
  side->addWidget(historyEmpty_);
  history_ = new ConversationList;
  history_->setObjectName("conversationHistory");
  history_->setAccessibleName(tr("对话历史"));
  side->addWidget(history_, 1);
  moreButton_ = new QPushButton(tr("加载更多"));
  moreButton_->setObjectName("loadMoreHistory");
  side->addWidget(moreButton_);

  historyRetry_ = new QPushButton(tr("重试加载对话"));
  historyRetry_->setObjectName("retryHistory");
  side->addWidget(historyRetry_);

  auto* accountBar = new QFrame;
  accountBar->setObjectName("accountBar");
  auto* accountLayout = new QVBoxLayout(accountBar);
  accountLayout->setContentsMargins(0, 8, 0, 0);
  account_ = new AccountMenu;
  accountLayout->addWidget(account_);
  side->addWidget(accountBar);

  auto* chat = new QWidget;
  chat->setObjectName("chatPane");
  auto* chatColumn = new QVBoxLayout(chat);
  chatColumn->setContentsMargins(0, 0, 0, 10);
  chatColumn->setSpacing(0);
  auto* header = new QFrame;
  header->setObjectName("chatHeader");
  header->setFixedHeight(48);
  auto* headerRow = new QHBoxLayout(header);
  headerRow->setContentsMargins(16, 0, 16, 0);
  auto* openSidebar = new HeaderButton(HeaderButton::Sidebar);
  openSidebar->setObjectName("openSidebar");
  openSidebar->setAccessibleName(tr("展开侧栏"));
  openSidebar->setToolTip(tr("展开侧栏"));
  openSidebar->hide();
  headerRow->addWidget(openSidebar);
  title_ = new ConversationTitle([this] { startTitleEdit(); }, tr("新对话"));
  title_->setObjectName("chatTitle");
  title_->setTextFormat(Qt::PlainText);
  title_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  headerRow->addWidget(title_, 1);
  titleEdit_ = new ConversationTitleEditor([this] { submitTitleEdit(false); });
  titleEdit_->setObjectName("chatTitleInput");
  titleEdit_->setAccessibleName(tr("对话标题"));
  titleEdit_->hide();
  headerRow->addWidget(titleEdit_);
  headerRow->addStretch();
  connect(titleEdit_, &QLineEdit::returnPressed, this, [this] { submitTitleEdit(true); });
  auto* cancelRename = new QShortcut(QKeySequence(Qt::Key_Escape), titleEdit_);
  cancelRename->setContext(Qt::WidgetShortcut);
  connect(cancelRename, &QShortcut::activated, this, [this] { finishTitleEdit(false); });
  chatThemeButton_ = new HeaderButton(HeaderButton::Theme);
  chatThemeButton_->setObjectName("chatThemeButton");
  headerRow->addWidget(chatThemeButton_);
  connect(chatThemeButton_, &QPushButton::clicked, this, &ChatWindow::setDarkTheme);
  connect(closeSidebar, &QPushButton::clicked, this, [sidebar, openSidebar] {
    sidebar->hide();
    openSidebar->show();
    openSidebar->setFocus();
  });
  connect(openSidebar, &QPushButton::clicked, this, [sidebar, openSidebar, closeSidebar] {
    openSidebar->hide();
    sidebar->show();
    closeSidebar->setFocus();
  });
  chatColumn->addWidget(header);

  auto* horizontal = new QHBoxLayout;
  horizontal->setContentsMargins(16, 0, 16, 0);
  auto* column = new QWidget;
  column->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
  column->setMaximumWidth(760);
  horizontal->addWidget(column);
  chatColumn->addLayout(horizontal, 1);
  chatBody_ = new QVBoxLayout(column);
  chatBody_->setContentsMargins(0, 0, 0, 0);
  chatBody_->setSpacing(5);
  chatBody_->addStretch();

  messagePages_ = new QStackedWidget;
  auto* empty = new QWidget;
  auto* emptyLayout = new QVBoxLayout(empty);
  emptyLayout->setContentsMargins(0, 0, 0, 0);
  emptyLayout->setSpacing(6);
  emptyLayout->addStretch(2);
  auto* greeting = new QHBoxLayout;
  greeting->addStretch();
  emptyMark_ = new BrandMark(29);
  greeting->addWidget(emptyMark_);
  greeting->setSpacing(9);
  emptyTitle_ = new QLabel;
  emptyTitle_->setObjectName("emptyTitle");
  emptyTitle_->setAlignment(Qt::AlignCenter);
  emptyTitle_->setWordWrap(true);
  greeting->addWidget(emptyTitle_);
  greeting->addStretch();
  emptyLayout->addLayout(greeting);
  emptyHint_ = new QLabel;
  emptyHint_->setObjectName("emptyHint");
  emptyHint_->setAlignment(Qt::AlignCenter);
  emptyHint_->setWordWrap(true);
  emptyLayout->addWidget(emptyHint_);
  conversationRetry_ = new QPushButton(tr("重试"));
  conversationRetry_->setObjectName("retryConversation");
  emptyLayout->addWidget(conversationRetry_, 0, Qt::AlignHCenter);
  emptyLayout->addStretch(3);
  messagePages_->addWidget(empty);

  transcript_ = new ChatTranscript;
  transcript_->setObjectName("transcript");
  transcript_->setAccessibleName(tr("对话消息"));
  connect(transcript_, &QTextBrowser::anchorClicked, this, &ChatWindow::handleTranscriptLink);
  connect(transcript_, &ChatTranscript::reasoningToggled, this, &ChatWindow::toggleReasoning);
  connect(transcript_, &ChatTranscript::richChanged, this, [this] { redrawTranscript(false); });
  messagePages_->addWidget(transcript_);
  chatBody_->addWidget(messagePages_, 1);

  auto* composerBox = new QFrame;
  composerBox->setObjectName("composerBox");
  auto* composerLayout = new QVBoxLayout(composerBox);
  composerLayout->setContentsMargins(10, 7, 8, 7);
  composerLayout->setSpacing(5);
  auto* composer = new ChatComposer;
  composer_ = composer;
  composer_->setObjectName("composer");
  composer_->setAccessibleName(tr("消息输入"));
  composer_->setPlaceholderText(tr("有什么我可以帮你？"));
  composer_->setFixedHeight(39);
  composerLayout->addWidget(composer_);
  promptLimit_ = new QLabel(tr("消息最多可输入 20,000 个字符，请缩短内容后发送。"));
  promptLimit_->setObjectName("promptLimitHint");
  promptLimit_->setWordWrap(true);
  composerLayout->addWidget(promptLimit_);
  connect(composer_, &QPlainTextEdit::blockCountChanged, this, [this](int count) {
    composer_->setFixedHeight(39 + (qMin(count, 5) - 1) * composer_->fontMetrics().lineSpacing());
  });
  connect(qApp, &QApplication::focusChanged, composerBox, [this, composerBox](QWidget* previous, QWidget* current) {
    if (previous != composer_ && current != composer_) return;
    composerBox->setProperty("editing", current == composer_);
    composerBox->style()->unpolish(composerBox);
    composerBox->style()->polish(composerBox);
    composerBox->update();
  });

  auto* actions = new QHBoxLayout;
  actions->setSpacing(9);
  actions->addStretch();
  models_ = new ModelPicker;
  actions->addWidget(models_);
  modelRetry_ = new QPushButton(tr("重试"));
  modelRetry_->setObjectName("retryModels");
  modelRetry_->setToolTip(tr("重新加载模型"));
  actions->addWidget(modelRetry_);

  stopButton_ = new QPushButton(QStringLiteral("■"));
  stopButton_->setObjectName("stopButton");
  stopButton_->setAccessibleName(tr("停止生成"));
  stopButton_->setToolTip(tr("停止生成"));
  stopButton_->setFixedSize(30, 30);
  actions->addWidget(stopButton_);
  sendButton_ = new QPushButton(QStringLiteral("↑"));
  sendButton_->setObjectName("sendButton");
  sendButton_->setProperty("variant", "primary");
  sendButton_->setAccessibleName(tr("发送消息"));
  sendButton_->setFixedSize(30, 30);
  sendButton_->setToolTip(tr("Enter 发送，Shift+Enter 换行"));
  composer->setSendButton(sendButton_);
  actions->addWidget(sendButton_);
  composerLayout->addLayout(actions);
  chatBody_->addWidget(composerBox);
  status_ = new QLabel;
  status_->setObjectName("chatStatus");
  status_->setTextFormat(Qt::PlainText);
  status_->setWordWrap(true);
  auto* feedback = new QHBoxLayout;
  feedback->setContentsMargins(0, 0, 0, 0);
  feedback->addWidget(status_, 1);
  chatRetry_ = new QPushButton(tr("重试"));
  chatRetry_->setObjectName("retryChat");
  feedback->addWidget(chatRetry_);
  connect(chatRetry_, &QPushButton::clicked, this, &ChatWindow::retryChat);
  chatBody_->addLayout(feedback);
  chatBody_->addStretch();

  page->addWidget(sidebar);
  page->addWidget(chat);
  page->setStretchFactor(0, 0);
  page->setStretchFactor(1, 1);
  page->setSizes({251, 889});
  pages_->addWidget(page);

  connect(newButton_, &QPushButton::clicked, this, &ChatWindow::newConversation);
  connect(historyRetry_, &QPushButton::clicked, this, [this] { status_->clear(); loadHistory(); });
  connect(modelRetry_, &QPushButton::clicked, this, [this] { status_->clear(); loadModels(); });
  connect(conversationRetry_, &QPushButton::clicked, this, [this] { status_->clear(); loadConversation(); });
  connect(moreButton_, &QPushButton::clicked, this, [this] { loadHistory(true); });
  connect(history_, &ConversationList::titleSubmitted, this, &ChatWindow::renameConversation);
  connect(history_, &ConversationList::titleRejected, status_, &QLabel::setText);
  connect(history_, &ConversationList::deleteRequested, this, &ChatWindow::deleteConversation);
  connect(history_, &QListWidget::currentItemChanged, this, [this](QListWidgetItem* item) {
    if (item) selectConversation(item->data(Qt::UserRole).toString(), item->text());
  });
  connect(account_, &AccountMenu::opened, this, &ChatWindow::loadTokenUsage);
  connect(account_, &AccountMenu::actionSelected, this, &ChatWindow::openAccount);
  connect(sendButton_, &QPushButton::clicked, this, &ChatWindow::sendMessage);
  connect(stopButton_, &QPushButton::clicked, this, &ChatWindow::stopStream);
  connect(composer_, &QPlainTextEdit::textChanged, this, &ChatWindow::updateControls);
  connect(models_, &ModelPicker::selectionEdited, this, [this] {
    modelEdits_.insert(conversationId_, models_->selection());
  });
  connect(transcript_, &QTextBrowser::textChanged, this, &ChatWindow::updateEmptyState);

}

void ChatWindow::setDarkTheme(bool dark)
{
  if (dark != darkTheme_) QSettings().setValue("appearance/dark", dark);
  darkTheme_ = dark;
  setProperty("darkTheme", dark);
  const auto& theme = chatTheme(dark);
  setPalette(theme.palette());
  setStyleSheet(theme.styleSheet());
  const auto label = dark ? tr("切换浅色模式") : tr("切换深色模式");
  for (auto* button : {loginThemeButton_, chatThemeButton_}) {
    button->setChecked(dark);
    button->setToolTip(label);
    button->setAccessibleName(label);
  }
  redrawTranscript();
}

void ChatWindow::updateControls()
{
  loginButton_->setEnabled(!authenticating_ && config_.error.isEmpty());
  identifierField_->setEnabled(!authenticating_ && config_.error.isEmpty());
  passwordField_->setEnabled(!authenticating_ && config_.error.isEmpty());

  const auto flight = pendingReplies_.value(conversationId_);
  const bool navigating = !loggingOut_ && !creatingConversation_;
  const bool unanswered = unansweredQuestion();
  const bool canCompose = navigating && !conversationBusy() && !unanswered;
  const auto content = composer_->toPlainText();
  const auto lastReply = messages_ && !messages_->isEmpty() ? messages_->last().toObject() : QJsonObject{};
  newButton_->setEnabled(navigating);
  history_->setEnabled(navigating);
  historyRetry_->setVisible(historyLoadFailed_);
  historyRetry_->setEnabled(navigating && !loadingHistory_);
  modelRetry_->setVisible(modelLoadFailed_);
  modelRetry_->setEnabled(navigating && !loadingModels_);
  moreButton_->setVisible(!historyCursor_.isEmpty());
  moreButton_->setEnabled(navigating && !loadingHistory_);
  account_->setEnabled(navigating);
  models_->setEnabled(navigating && conversationReady_ && !loadingConversation_ && !selectingReply_ && models_->hasModels());
  composer_->setReadOnly(!canCompose);
  if (loadingConversation_ || !conversationReady_) composer_->setPlaceholderText(tr("等待对话加载"));
  else if (creatingConversation_) composer_->setPlaceholderText(tr("正在创建对话…"));
  else if (flight) composer_->setPlaceholderText(flight->accepted ? tr("正在等待回复…") : tr("正在发送…"));
  else if (serverGenerating_) composer_->setPlaceholderText(tr("此对话正在生成…"));
  else if (unanswered) composer_->setPlaceholderText(tr("重试上一条消息，或新建对话"));
  else composer_->setPlaceholderText(tr("有什么我可以帮你？"));
  const bool overLimit = content.size() > kMaxPromptLength;
  promptLimit_->setVisible(overLimit);
  sendButton_->setEnabled(canCompose && models_->hasModels() && !overLimit && !content.trimmed().isEmpty());
  sendButton_->setVisible(!flight);
  stopButton_->setVisible(bool(flight));
  stopButton_->setEnabled(flight && !flight->terminal && !flight->stopping);
  chatRetry_->setVisible(navigating && !loadingConversation_ && !selectingReply_ && !flight &&
                         (conversationLoadFailed_ || (!serverGenerating_ &&
                          (unconfirmedReplies_.contains(conversationId_) || unanswered ||
                           lastReply.value("state") == "failed"))));
  updateEmptyState();
}

void ChatWindow::updateEmptyState()
{
  const bool empty = transcript_->document()->isEmpty();
  const bool generating = pendingReplies_.contains(conversationId_);
  const bool welcome = empty && conversationId_.isEmpty() && !creatingConversation_;
  title_->setVisible(!welcome && editingTitleId_.isEmpty());
  title_->setToolTip(conversationId_.isEmpty() ? QString{} : tr("双击重命名对话"));
  historyEmpty_->setVisible(history_->count() == 0 && !loadingHistory_ && !historyLoadFailed_);
  emptyMark_->setVisible(welcome);
  messagePages_->setCurrentIndex(empty ? 0 : 1);
  messagePages_->setMaximumHeight(welcome ? 64 : QWIDGETSIZE_MAX);
  chatBody_->setStretch(0, welcome ? 2 : 0);
  chatBody_->setStretch(1, welcome ? 0 : 1);
  chatBody_->setStretch(4, welcome ? 3 : 0);
  conversationRetry_->setVisible(empty && !conversationReady_ && !loadingConversation_);
  if (!empty) return;
  if (loadingConversation_) {
    emptyTitle_->setText(tr("正在读取对话…"));
    emptyHint_->clear();
  } else if (generating || creatingConversation_) {
    emptyTitle_->setText(tr("正在等待回复…"));
    emptyHint_->clear();
  } else if (!conversationReady_) {
    emptyTitle_->setText(tr("无法打开对话"));
    emptyHint_->clear();
  } else {
    emptyTitle_->setText(welcome ? tr("今天，有什么想聊的？") : tr("还没有消息"));
    emptyHint_->clear();
  }
  emptyHint_->setVisible(!emptyHint_->text().isEmpty());
}
