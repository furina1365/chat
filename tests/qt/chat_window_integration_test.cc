#include "ChatWindow.hpp"
#include "chat_service_fixture.hpp"

#include <QAction>
#include <QClipboard>
#include <QDialog>
#include <QHostAddress>
#include <QInputMethodEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTimer>
#include <QtTest>

namespace {

using namespace qt_test;

struct TestWindow {
  explicit TestWindow(const QUrl& server) : window(ClientConfig{{}, server, {}}) { window.show(); }

  void submit(const QString& secret = QStringLiteral("test-password"))
  {
    identifier->setText(QStringLiteral(" demo_user "));
    password->setText(secret);
    QTest::mouseClick(loginButton, Qt::LeftButton);
  }

  void send(const QString& content)
  {
    composer->setPlainText(content);
    QTest::keyClick(composer, Qt::Key_Return);
  }

  void openConversation(const QString& name)
  {
    const auto matches = history->findItems(name, Qt::MatchExactly);
    QCOMPARE(matches.size(), 1);
    const auto item = history->visualItemRect(matches[0]);
    QVERIFY(!item.isEmpty());
    QTest::mouseClick(history->viewport(), Qt::LeftButton, {}, item.center());
  }

  void openAccountAction(const char* name)
  {
    QTest::mouseClick(account, Qt::LeftButton);
    QTRY_VERIFY(accountMenu->isVisible());
    auto* action = accountMenu->findChild<QAction*>(name);
    QVERIFY(action && action->isEnabled());
    QTest::mouseClick(accountMenu, Qt::LeftButton, {}, accountMenu->actionGeometry(action).center());
  }

  bool hasReplyAction(const QString& href) const
  {
    for (auto block = transcript->document()->begin(); block.isValid(); block = block.next()) {
      for (auto i = block.begin(); !i.atEnd(); ++i) {
        if (i.fragment().charFormat().anchorHref() == href) return true;
      }
    }
    return false;
  }

  void activateReplyAction(const QString& href)
  {
    QVERIFY(hasReplyAction(href));
    transcript->anchorClicked(QUrl(href));
  }

  ChatWindow window;
  QLineEdit* identifier = window.findChild<QLineEdit*>("identifier");
  QLineEdit* password = window.findChild<QLineEdit*>("password");
  QPushButton* loginButton = window.findChild<QPushButton*>("loginButton");
  QLabel* loginStatus = window.findChild<QLabel*>("loginStatus");
  QWidget* loginPage = window.findChild<QWidget*>("loginPage");
  QWidget* chatPage = window.findChild<QWidget*>("chatPage");
  QPushButton* model = window.findChild<QPushButton*>("models");
  QListWidget* history = window.findChild<QListWidget*>("conversationHistory");
  QPlainTextEdit* composer = window.findChild<QPlainTextEdit*>("composer");
  QPushButton* stop = window.findChild<QPushButton*>("stopButton");
  QPushButton* retry = window.findChild<QPushButton*>("retryChat");
  QPushButton* newConversation = window.findChild<QPushButton*>("newConversation");
  QTextBrowser* transcript = window.findChild<QTextBrowser*>("transcript");
  QLabel* status = window.findChild<QLabel*>("chatStatus");
  QLabel* title = window.findChild<QLabel*>("chatTitle");
  QLineEdit* titleEditor = window.findChild<QLineEdit*>("chatTitleInput");
  QPushButton* sendButton = window.findChild<QPushButton*>("sendButton");
  QPushButton* moreHistory = window.findChild<QPushButton*>("loadMoreHistory");
  QPushButton* retryConversation = window.findChild<QPushButton*>("retryConversation");
  QPushButton* account = window.findChild<QPushButton*>("accountEntry");
  QMenu* accountMenu = window.findChild<QMenu*>("accountMenu");
};

class ChatWindowTest : public QObject {
  Q_OBJECT

private slots:
  void initTestCase()
  {
    QVERIFY(settings_.isValid());
    QLocale::setDefault(QLocale::c());
    QCoreApplication::setOrganizationName("Chat Qt tests");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings_.path());
  }

  void blocksLoginUntilConfigurationAllowsIt_data()
  {
    QTest::addColumn<bool>("turnstileEnabled");
    QTest::addColumn<bool>("configAvailable");
    QTest::addColumn<QString>("expectedMessage");
    QTest::newRow("turnstile") << true << true << QStringLiteral("此服务器要求 Turnstile 验证，请使用网页版登录。");
    QTest::newRow("config-unavailable") << false << false << QStringLiteral("登录配置暂不可用。");
  }

  void blocksLoginUntilConfigurationAllowsIt()
  {
    QFETCH(bool, turnstileEnabled);
    QFETCH(bool, configAvailable);
    QFETCH(QString, expectedMessage);
    ChatService server;
    server.turnstileEnabled = turnstileEnabled;
    server.configAvailable = configAvailable;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();

    QTRY_COMPARE(ui.loginStatus->text(), expectedMessage);
    QVERIFY(ui.loginPage->isVisible());
    QVERIFY(!ui.chatPage->isVisible());
    QVERIFY(ui.loginButton->isEnabled());
    QVERIFY(ui.password->text().isEmpty());
    QCOMPARE(server.requests.size(), 1);
    QCOMPARE(server.requests[0].method, QByteArray("GET"));
    QCOMPARE(server.requests[0].path, QByteArray("/api/auth/config"));
    QVERIFY(server.requests[0].body.isEmpty());

    server.turnstileEnabled = false;
    server.configAvailable = true;
    ui.submit();
    QTRY_VERIFY(ui.chatPage->isVisible());
    QVERIFY(server.requests.size() >= 3);
    QCOMPARE(server.requests[1].path, QByteArray("/api/auth/config"));
    QCOMPARE(server.requests[2].path, QByteArray("/api/auth/login"));
  }

  void loadsModelsAndHistoryAfterLogin()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();

    QTRY_VERIFY(ui.chatPage->isVisible());
    QTRY_COMPARE(ui.model->toolTip(), QStringLiteral("test / small"));
    QTRY_COMPARE(ui.history->count(), 1);
    QCOMPARE(ui.history->item(0)->text(), QStringLiteral("历史对话"));
    QVERIFY(ui.password->text().isEmpty());
    QCOMPARE(server.requests.size(), 4);
    QCOMPARE(server.requests[0].path, QByteArray("/api/auth/config"));
    QCOMPARE(server.requests[1].path, QByteArray("/api/auth/login"));
    const QJsonObject credentials{{"identifier", "demo_user"}, {"password", "test-password"}};
    QCOMPARE(server.requests[1].body, credentials);
  }

  void acceptsCorrectedPasswordAfterFailedLogin()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit(QStringLiteral("wrong-password"));

    QTRY_COMPARE(ui.loginStatus->text(), QStringLiteral("用户名或密码错误。"));
    QVERIFY(ui.loginPage->isVisible());
    QVERIFY(ui.password->text().isEmpty());
    QCOMPARE(server.requests.size(), 2);

    ui.submit();
    QTRY_VERIFY(ui.chatPage->isVisible());
    QTRY_COMPARE(ui.history->count(), 1);
  }

  void opensHistoryWithItsRecordedModel()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    QTRY_COMPARE(ui.model->toolTip(), QStringLiteral("test / small"));

    ui.openConversation(QStringLiteral("历史对话"));
    QTRY_VERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史问题")));
    QTRY_VERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));
    QCOMPARE(ui.model->toolTip(), QStringLiteral("test / large · Max"));
    QVERIFY(!ui.composer->isReadOnly());
    const auto detail = server.requestsFor("GET", "/api/conversation");
    QCOMPARE(detail.size(), 1);
    QCOMPARE(detail[0].query.queryItemValue("id"), QStringLiteral("42"));
    QVERIFY(server.requestsFor("POST", "/api/chat").isEmpty());
  }

  void keepsHistoryTitleUntilRenameSucceeds()
  {
    ChatService server;
    server.rejectNextRename = true;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    const auto original = QStringLiteral("历史对话");
    const auto renamed = QStringLiteral("修改后的标题🙂");
    ui.openConversation(original);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));

    QTest::mouseDClick(ui.title, Qt::LeftButton);
    QTRY_VERIFY(ui.titleEditor->isVisible());
    ui.titleEditor->setText(QStringLiteral("取消这次修改"));
    QTest::keyClick(ui.titleEditor, Qt::Key_Escape);
    QTRY_VERIFY(!ui.titleEditor->isVisible());
    QCOMPARE(ui.title->text(), original);
    QCOMPARE(ui.history->item(0)->text(), original);
    QVERIFY(server.requestsFor("POST", "/api/conversation/rename").isEmpty());

    QTest::mouseDClick(ui.title, Qt::LeftButton);
    QTRY_VERIFY(ui.titleEditor->isVisible());
    ui.titleEditor->setText(renamed);
    QTest::keyClick(ui.titleEditor, Qt::Key_Return);
    QTRY_COMPARE(ui.status->text(), QStringLiteral("暂时无法保存对话标题。"));
    QCOMPARE(ui.title->text(), original);
    QCOMPARE(ui.history->item(0)->text(), original);
    QCOMPARE(server.requestsFor("POST", "/api/conversation/rename").size(), 1);

    QTest::mouseDClick(ui.title, Qt::LeftButton);
    QTRY_VERIFY(ui.titleEditor->isVisible());
    ui.titleEditor->setText(QStringLiteral("  ") + renamed + QStringLiteral("  "));
    QTest::keyClick(ui.titleEditor, Qt::Key_Return);
    QTRY_COMPARE(ui.title->text(), renamed);
    QTRY_COMPARE(ui.history->item(0)->text(), renamed);
    QVERIFY(!ui.titleEditor->isVisible());
    QVERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));
    const auto attempts = server.requestsFor("POST", "/api/conversation/rename");
    QCOMPARE(attempts.size(), 2);
    const QJsonObject expected{{"conversation_id", "42"}, {"title", renamed}};
    QCOMPARE(attempts[0].body, expected);
    QCOMPARE(attempts[1].body, expected);
    QTRY_COMPARE(server.requestsFor("GET", "/api/conversations").size(), 2);

    QTest::mouseClick(ui.newConversation, Qt::LeftButton);
    ui.openConversation(renamed);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));
    QCOMPARE(ui.title->text(), renamed);
    QCOMPARE(server.requestsFor("GET", "/api/conversation").size(), 2);
  }

  void keepsDraftsAndRepliesWithTheirConversations()
  {
    ChatService server;
    server.deferFirstDelta = true;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    QTRY_VERIFY(ui.model->isEnabled());
    const auto original = QStringLiteral("历史对话");
    const auto oldDraft = QStringLiteral("历史对话的草稿");
    const auto question = QStringLiteral("在后台继续生成");
    const auto newDraft = QStringLiteral("新对话里的下一条草稿🙂");
    ui.openConversation(original);
    QTRY_VERIFY(!ui.composer->isReadOnly());
    ui.composer->setPlainText(oldDraft);
    QTest::mouseClick(ui.newConversation, Qt::LeftButton);
    QTRY_VERIFY(ui.composer->toPlainText().isEmpty());
    ui.send(question);
    QTRY_COMPARE(server.requestsFor("POST", "/api/chat").size(), 1);
    QTRY_VERIFY(ui.stop->isVisible());
    QVERIFY(!ui.transcript->toPlainText().contains(kPartialReply));
    QTRY_COMPARE(server.requestsFor("GET", "/api/conversations").size(), 2);

    ui.openConversation(original);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));
    QCOMPARE(ui.composer->toPlainText(), oldDraft);
    QVERIFY(!ui.composer->isReadOnly());
    QVERIFY(!ui.stop->isVisible());
    QVERIFY(!ui.transcript->toPlainText().contains(kPartialReply));

    server.sendFirstDelta();
    server.sendFinalDelta();
    server.finishReply();
    QTRY_COMPARE(server.requestsFor("GET", "/api/conversations").size(), 3);
    QCOMPARE(ui.title->text(), original);
    QCOMPARE(ui.composer->toPlainText(), oldDraft);
    QVERIFY(ui.status->text().isEmpty());
    QVERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));
    QVERIFY(!ui.transcript->toPlainText().contains(kPartialReply));
    QVERIFY(!ui.transcript->toPlainText().contains(kFinalDelta));

    ui.openConversation(question);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply + kFinalDelta));
    QCOMPARE(ui.transcript->toPlainText().count(question), 1);
    QVERIFY(ui.composer->toPlainText().isEmpty());
    ui.composer->setPlainText(newDraft);
    ui.openConversation(original);
    QTRY_VERIFY(!ui.composer->isReadOnly());
    QCOMPARE(ui.composer->toPlainText(), oldDraft);
    ui.openConversation(question);
    QTRY_VERIFY(!ui.composer->isReadOnly());
    QCOMPARE(ui.composer->toPlainText(), newDraft);
    QCOMPARE(server.requestsFor("POST", "/api/chat").size(), 1);
  }

  void streamsFirstReplyAndReloadsItsSavedMessages()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_VERIFY(ui.model->isEnabled());

    const auto question = QStringLiteral("123456789012345678901234567🙂你好");
    ui.send(question);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply));
    QVERIFY(ui.stop->isVisible() && ui.stop->isEnabled());
    QVERIFY(ui.composer->isReadOnly());
    QVERIFY(!ui.transcript->toPlainText().contains(kFinalDelta));
    QVERIFY(server.requestsFor("GET", "/api/conversation").isEmpty());

    const auto creation = server.requestsFor("POST", "/api/conversations");
    QCOMPARE(creation.size(), 1);
    QCOMPARE(creation[0].body.value("title").toString(), QStringLiteral("123456789012345678901234567🙂"));
    const auto chat = server.requestsFor("POST", "/api/chat");
    QCOMPARE(chat.size(), 1);
    QCOMPARE(chat[0].body.value("conversation_id").toString(), QStringLiteral("43"));
    QCOMPARE(chat[0].body.value("provider").toString(), QStringLiteral("test"));
    QCOMPARE(chat[0].body.value("model").toString(), QStringLiteral("small"));
    QCOMPARE(chat[0].body.value("content").toString(), question);
    QVERIFY(!chat[0].body.value("request_id").toString().isEmpty());
    QVERIFY(chat[0].body.value("stream").toBool());
    QCOMPARE(chat[0].headers.value("accept"), QByteArray("text/event-stream"));

    server.sendFinalDelta();
    QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply + kFinalDelta));
    QVERIFY(ui.stop->isEnabled());
    server.finishReply();
    QTRY_VERIFY(!ui.composer->isReadOnly());
    QVERIFY(!ui.stop->isVisible());
    QCOMPARE(ui.transcript->toPlainText().count(question), 1);
    QCOMPARE(ui.transcript->toPlainText().count(kPartialReply + kFinalDelta), 1);
    const auto detail = server.requestsFor("GET", "/api/conversation");
    QCOMPARE(detail.size(), 1);
    QCOMPARE(detail[0].query.queryItemValue("id"), QStringLiteral("43"));
  }

  void stopsActiveReplyAndKeepsItsPartialContent()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_VERIFY(ui.model->isEnabled());
    ui.send(QStringLiteral("停止测试"));
    QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply));
    QVERIFY(ui.stop->isVisible() && ui.stop->isEnabled());

    QTest::mouseClick(ui.stop, Qt::LeftButton);
    QTRY_COMPARE(server.requestsFor("POST", "/api/chat/stop").size(), 1);
    const auto chat = server.requestsFor("POST", "/api/chat");
    QCOMPARE(chat.size(), 1);
    const QJsonObject expected{{"conversation_id", chat[0].body.value("conversation_id")},
                               {"request_id", chat[0].body.value("request_id")}};
    QVERIFY(!expected.value("request_id").toString().isEmpty());
    QCOMPARE(server.requestsFor("POST", "/api/chat/stop").constFirst().body, expected);
    QTRY_VERIFY(server.replyConnectionClosed());
    QTRY_VERIFY(!ui.composer->isReadOnly());
    QVERIFY(!ui.stop->isVisible());
    QVERIFY(ui.transcript->toPlainText().contains(kPartialReply));
    QVERIFY(ui.transcript->toPlainText().contains(QStringLiteral("生成已停止。")));
  }

  void retriesUnacceptedReplyWithTheSameRequest()
  {
    ChatService server;
    server.rejectNextReply = true;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_VERIFY(ui.model->isEnabled());
    const auto question = QStringLiteral("请保留这段草稿🙂");
    ui.send(question);

    QTRY_COMPARE(ui.status->text(), QStringLiteral("模型暂不可用，请重试。"));
    QTRY_VERIFY(ui.retry->isVisible() && ui.retry->isEnabled());
    QCOMPARE(ui.composer->toPlainText(), question);
    QVERIFY(!ui.transcript->toPlainText().contains(question));
    QCOMPARE(server.requestsFor("POST", "/api/chat").size(), 1);

    QTest::mouseClick(ui.retry, Qt::LeftButton);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply));
    const auto attempts = server.requestsFor("POST", "/api/chat");
    QCOMPARE(attempts.size(), 2);
    QVERIFY(!attempts[0].body.value("request_id").toString().isEmpty());
    QCOMPARE(attempts[0].body, attempts[1].body);
    QCOMPARE(server.requestsFor("POST", "/api/conversations").size(), 1);

    server.finishReply();
    QTRY_VERIFY(!ui.composer->isReadOnly());
    QCOMPARE(ui.transcript->toPlainText().count(question), 1);
    QVERIFY(ui.composer->toPlainText().isEmpty());
    QVERIFY(!ui.retry->isVisible());
  }

  void returnsToLoginAfterSessionEnds_data()
  {
    QTest::addColumn<int>("status");
    QTest::newRow("expired") << 401;
    QTest::newRow("replaced") << 409;
  }

  void returnsToLoginAfterSessionEnds()
  {
    QFETCH(int, status);
    ChatService server;
    server.modelsSessionError = status;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();

    QTRY_COMPARE(ui.loginStatus->text(), QStringLiteral("登录会话已失效，请重新登录。"));
    QVERIFY(ui.loginPage->isVisible());
    QVERIFY(!ui.chatPage->isVisible());
    QVERIFY(ui.password->text().isEmpty());
    QVERIFY(ui.history->count() == 0);
    QCOMPARE(server.requestsFor("GET", "/api/models").size(), 1);

    server.modelsSessionError = 0;
    ui.submit();
    QTRY_VERIFY(ui.chatPage->isVisible());
    QTRY_COMPARE(ui.history->count(), 1);
  }

  void paginatesHistoryAndDeduplicatesOverlap()
  {
    ChatService server;
    server.paginateHistory = true;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();

    QTRY_VERIFY(ui.moreHistory->isVisible() && ui.moreHistory->isEnabled());
    QCOMPARE(ui.history->count(), 1);
    QTest::mouseClick(ui.moreHistory, Qt::LeftButton);
    QTRY_COMPARE(ui.history->count(), 3);
    QVERIFY(!ui.moreHistory->isVisible());
    QCOMPARE(ui.history->item(0)->text(), QStringLiteral("历史对话"));
    QCOMPARE(ui.history->item(1)->text(), QStringLiteral("第二页较新对话"));
    QCOMPARE(ui.history->item(2)->text(), QStringLiteral("第二页较旧对话"));
    const auto pages = server.requestsFor("GET", "/api/conversations");
    QCOMPARE(pages.size(), 2);
    QCOMPARE(pages[0].query.queryItemValue("limit"), QStringLiteral("50"));
    QCOMPARE(pages[1].query.queryItemValue("before_updated_at"), QStringLiteral("1"));
    QCOMPARE(pages[1].query.queryItemValue("before_id"), QStringLiteral("42"));
  }

  void retriesAnUnavailableHistoryDetail()
  {
    ChatService server;
    server.rejectNextDetail = true;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openConversation(QStringLiteral("历史对话"));

    QTRY_VERIFY(ui.retryConversation->isVisible() && ui.retryConversation->isEnabled());
    QCOMPARE(ui.status->text(), QStringLiteral("对话暂时无法读取。"));
    QVERIFY(ui.composer->isReadOnly());
    QCOMPARE(ui.history->count(), 1);
    QTest::mouseClick(ui.retryConversation, Qt::LeftButton);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));
    QVERIFY(!ui.composer->isReadOnly());
    QVERIFY(!ui.retryConversation->isVisible());
    const auto reads = server.requestsFor("GET", "/api/conversation");
    QCOMPARE(reads.size(), 2);
    QCOMPARE(reads[0].query.queryItemValue("id"), QStringLiteral("42"));
    QCOMPARE(reads[1].query.queryItemValue("id"), QStringLiteral("42"));
  }

  void deletingTheOpenConversationClearsItsDraft()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openConversation(QStringLiteral("历史对话"));
    QTRY_VERIFY(!ui.composer->isReadOnly());
    ui.composer->setPlainText(QStringLiteral("被删除对话的草稿"));

    const auto row = ui.history->visualItemRect(ui.history->item(0));
    QVERIFY(!row.isEmpty());
    const QPoint remove(row.right() - 12, row.center().y());
    QTest::mouseMove(ui.history->viewport(), remove);
    QTest::mouseClick(ui.history->viewport(), Qt::LeftButton, {}, remove);
    QTRY_COMPARE(ui.history->count(), 0);
    QTRY_COMPARE(server.requestsFor("GET", "/api/conversations").size(), 2);
    const auto deletions = server.requestsFor("POST", "/api/conversation/delete");
    QCOMPARE(deletions.size(), 1);
    QCOMPARE(deletions[0].body.value("conversation_id").toString(), QStringLiteral("42"));
    QVERIFY(ui.composer->toPlainText().isEmpty());
    QVERIFY(ui.transcript->toPlainText().isEmpty());
    QVERIFY(!ui.composer->isReadOnly());
  }

  void switchesBetweenSavedReplyVersions()
  {
    ChatService server;
    server.showReplyVersions = true;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openConversation(QStringLiteral("历史对话"));
    QTRY_VERIFY(ui.hasReplyAction(QStringLiteral("chat-version:92/93")));

    ui.activateReplyAction(QStringLiteral("chat-version:92/93"));
    QTRY_VERIFY(ui.transcript->toPlainText().contains(QStringLiteral("另一版历史回答")));
    QCOMPARE(ui.transcript->toPlainText().count(QStringLiteral("历史问题")), 1);
    QVERIFY(!ui.hasReplyAction(QStringLiteral("chat-version:92/93")));
    QTRY_VERIFY(ui.hasReplyAction(QStringLiteral("chat-version:93/92")));
    ui.activateReplyAction(QStringLiteral("chat-version:93/92"));
    QTRY_VERIFY(!ui.transcript->toPlainText().contains(QStringLiteral("另一版历史回答")));
    QTRY_VERIFY(ui.hasReplyAction(QStringLiteral("chat-version:92/93")));
    const auto choices = server.requestsFor("POST", "/api/conversation/select");
    QCOMPARE(choices.size(), 2);
    const QJsonObject next{{"conversation_id", "42"}, {"message_id", "93"}};
    const QJsonObject previous{{"conversation_id", "42"}, {"message_id", "92"}};
    QCOMPARE(choices[0].body, next);
    QCOMPARE(choices[1].body, previous);
    QVERIFY(server.requestsFor("POST", "/api/chat").isEmpty());
  }

  void continuesReplyWithoutDuplicatingItsPrefix()
  {
    ChatService server;
    server.allowContinuation = true;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openConversation(QStringLiteral("历史对话"));
    const auto prefix = QStringLiteral("历史回答");
    const auto expected = prefix + kPartialReply;
    QTRY_VERIFY(ui.hasReplyAction(QStringLiteral("chat-continue:92")));

    ui.activateReplyAction(QStringLiteral("chat-continue:92"));
    QTRY_VERIFY(ui.transcript->toPlainText().contains(expected));
    QVERIFY(ui.stop->isVisible());
    QCOMPARE(ui.transcript->toPlainText().count(prefix), 1);
    const auto calls = server.requestsFor("POST", "/api/chat");
    QCOMPARE(calls.size(), 1);
    const auto requestId = calls[0].body.value("request_id").toString();
    QVERIFY(!requestId.isEmpty());
    const QJsonObject request{{"conversation_id", "42"}, {"continue_message_id", "92"}, {"continue_from", "history-etag"},
                              {"request_id", requestId}, {"stream", true}};
    QCOMPARE(calls[0].body, request);
    server.finishReply();
    QTRY_VERIFY(!ui.composer->isReadOnly());
    QCOMPARE(ui.transcript->toPlainText().count(expected), 1);
    QVERIFY(ui.hasReplyAction(QStringLiteral("chat-copy:92")));
  }

  void regeneratesUsingTheCurrentModelAndOriginalQuestion()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openConversation(QStringLiteral("历史对话"));
    QTRY_VERIFY(ui.hasReplyAction(QStringLiteral("chat-regenerate:92")));
    ui.activateReplyAction(QStringLiteral("chat-regenerate:92"));
    QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply));
    QVERIFY(ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));
    const auto calls = server.requestsFor("POST", "/api/chat");
    QCOMPARE(calls.size(), 1);
    const auto requestId = calls[0].body.value("request_id").toString();
    QVERIFY(!requestId.isEmpty());
    const QJsonObject request{{"conversation_id", "42"}, {"regenerate_message_id", "91"}, {"provider", "test"},
                              {"model", "large"}, {"reasoning_effort", "max"}, {"request_id", requestId}, {"stream", true}};
    QCOMPARE(calls[0].body, request);
    server.finishReply();
    QTRY_VERIFY(!ui.composer->isReadOnly());
    QCOMPARE(ui.transcript->toPlainText().count(QStringLiteral("历史问题")), 1);
    QVERIFY(!ui.transcript->toPlainText().contains(QStringLiteral("历史回答")));
    QVERIFY(ui.hasReplyAction(QStringLiteral("chat-copy:94")));
  }

  void reloadsSavedReplyWhenTerminalEventIsMissing()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_VERIFY(ui.model->isEnabled());
    const auto question = QStringLiteral("连接结束后恢复消息");
    ui.send(question);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply));
    server.sendFinalDelta();
    server.finishReply(false);

    QTRY_VERIFY(!ui.composer->isReadOnly());
    QCOMPARE(ui.status->text(), QStringLiteral("回复流已中断，正在查询已保存的消息。"));
    QCOMPARE(ui.transcript->toPlainText().count(question), 1);
    QCOMPARE(ui.transcript->toPlainText().count(kPartialReply + kFinalDelta), 1);
    QCOMPARE(server.requestsFor("GET", "/api/conversation").size(), 1);
    QCOMPARE(server.requestsFor("POST", "/api/chat").size(), 1);
    QVERIFY(!ui.retry->isVisible());
  }

  void copiesTheSavedReplyFromItsAction()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openConversation(QStringLiteral("历史对话"));
    QTRY_VERIFY(ui.hasReplyAction(QStringLiteral("chat-copy:92")));
    const auto previous = QApplication::clipboard()->text();
    ui.activateReplyAction(QStringLiteral("chat-copy:92"));
    const auto copied = QApplication::clipboard()->text();
    QApplication::clipboard()->setText(previous);
    QCOMPARE(copied, QStringLiteral("历史回答"));
    QCOMPARE(ui.status->text(), QStringLiteral("已复制回复。"));
    QVERIFY(server.requestsFor("POST", "/api/chat").isEmpty());
  }

  void composerRespectsLineBreaksImeAndModelChoice()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_VERIFY(ui.model->isEnabled());

    auto* menu = ui.window.findChild<QMenu*>("modelMenu");
    QVERIFY(menu);
    QTest::mouseClick(ui.model, Qt::LeftButton);
    QTRY_VERIFY(menu->isVisible());
    for (auto* action : menu->actions()) {
      if (action->toolTip() == "test / large") {
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(action).center());
        break;
      }
    }
    QTRY_COMPARE(ui.model->toolTip(), QStringLiteral("test / large · High"));
    QTest::mouseClick(ui.model, Qt::LeftButton);
    QTRY_VERIFY(menu->isVisible());
    auto* effort = menu->findChild<QSlider*>("reasoningEffortSlider");
    QVERIFY(effort && effort->isVisible());
    QTest::keyClick(effort, Qt::Key_End);
    QTRY_COMPARE(ui.model->toolTip(), QStringLiteral("test / large · Max"));
    QTest::keyClick(menu, Qt::Key_Escape);
    ui.composer->setPlainText(QStringLiteral("第一行"));
    ui.composer->moveCursor(QTextCursor::End);
    QTest::keyClick(ui.composer, Qt::Key_Return, Qt::ShiftModifier);
    QInputMethodEvent preedit(QStringLiteral("di er hang"), {});
    QApplication::sendEvent(ui.composer, &preedit);
    QTest::keyClick(ui.composer, Qt::Key_Return);
    QVERIFY(ui.sendButton->isEnabled());
    QVERIFY(!ui.composer->isReadOnly());
    QVERIFY(server.requestsFor("POST", "/api/conversations").isEmpty());
    QInputMethodEvent commit;
    commit.setCommitString(QStringLiteral("第二行🙂"));
    QApplication::sendEvent(ui.composer, &commit);
    const auto content = QStringLiteral("第一行\n第二行🙂");
    QCOMPARE(ui.composer->toPlainText(), content);
    QTest::keyClick(ui.composer, Qt::Key_Return);
    QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply));
    const auto requests = server.requestsFor("POST", "/api/chat");
    QCOMPARE(requests.size(), 1);
    QCOMPARE(requests[0].body.value("content").toString(), content);
    QCOMPARE(requests[0].body.value("model").toString(), QStringLiteral("large"));
    QCOMPARE(requests[0].body.value("reasoning_effort").toString(), QStringLiteral("max"));
    server.finishReply();
    QTRY_VERIFY(!ui.composer->isReadOnly());
  }

  void composerEnforcesThePromptLimit_data()
  {
    QTest::addColumn<QString>("content");
    QTest::addColumn<bool>("allowed");
    QTest::newRow("whitespace") << QStringLiteral("  \n\t ") << false;
    QTest::newRow("exact-limit") << QString(20'000, QChar('a')) << true;
    QTest::newRow("over-limit") << QString(20'001, QChar('a')) << false;
  }

  void composerEnforcesThePromptLimit()
  {
    QFETCH(QString, content);
    QFETCH(bool, allowed);
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_VERIFY(ui.model->isEnabled());
    ui.composer->setPlainText(content);
    QCOMPARE(ui.sendButton->isEnabled(), allowed);
    const auto* hint = ui.window.findChild<QLabel*>("promptLimitHint");
    QCOMPARE(hint->isVisible(), content.size() > 20'000);

    QTest::keyClick(ui.composer, Qt::Key_Return);
    if (allowed) {
      QTRY_VERIFY(ui.transcript->toPlainText().contains(kPartialReply));
      const auto requests = server.requestsFor("POST", "/api/chat");
      QCOMPARE(requests.size(), 1);
      QCOMPARE(requests[0].body.value("content").toString(), content);
      server.finishReply();
      QTRY_VERIFY(!ui.composer->isReadOnly());
    } else {
      QCOMPARE(ui.composer->toPlainText(), content);
      QVERIFY(server.requestsFor("POST", "/api/conversations").isEmpty());
      QVERIFY(server.requestsFor("POST", "/api/chat").isEmpty());
    }
  }

  void showsUsageAndLogsOutFromTheAccountMenu()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.composer->setPlainText(QStringLiteral("会话结束后清除的草稿"));
    QTest::mouseClick(ui.account, Qt::LeftButton);
    QTRY_VERIFY(ui.accountMenu->isVisible());
    const auto* personal = ui.accountMenu->findChild<QLabel*>("personalTokenUsage");
    const auto* site = ui.accountMenu->findChild<QLabel*>("siteTokenUsage");
    QTRY_COMPARE(personal->text(), QStringLiteral("12 / 50"));
    QCOMPARE(site->text(), QStringLiteral("30 / 100"));
    QVERIFY(personal->toolTip().contains(QStringLiteral("尚未报告完整用量")));
    QTest::mouseClick(ui.accountMenu->findChild<QPushButton*>("logoutButton"), Qt::LeftButton);
    QTRY_COMPARE(ui.loginStatus->text(), QStringLiteral("已退出当前设备。"));
    QVERIFY(ui.loginPage->isVisible());
    QVERIFY(ui.composer->toPlainText().isEmpty());
    QCOMPARE(ui.history->count(), 0);
    const auto requests = server.requestsFor("POST", "/api/auth/logout");
    QCOMPARE(requests.size(), 1);
    QVERIFY(requests[0].body.isEmpty());
  }

  void changesUsernameInTheCurrentSession()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openAccountAction("changeUsername");
    auto* dialog = ui.window.findChild<QDialog*>("accountDialog");
    QVERIFY(dialog && dialog->isVisible());
    auto* name = dialog->findChild<QLineEdit*>("newUsername");
    QCOMPARE(name->text(), QStringLiteral("demo_user"));
    name->setText(QStringLiteral("  renamed_user  "));
    QTest::mouseClick(dialog->findChild<QPushButton*>("saveUsername"), Qt::LeftButton);
    QTRY_COMPARE(dialog->findChild<QLabel*>("accountStatus")->text(), QStringLiteral("用户名已更新。"));
    QVERIFY(ui.account->accessibleName().contains(QStringLiteral("renamed_user")));
    const auto requests = server.requestsFor("POST", "/api/auth/username");
    QCOMPARE(requests.size(), 1);
    QCOMPARE(requests[0].body.value("username").toString(), QStringLiteral("renamed_user"));
    QVERIFY(ui.chatPage->isVisible());
  }

  void validatesPasswordConfirmationAndSignsOutAfterChangingIt()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openAccountAction("changePassword");
    auto* dialog = ui.window.findChild<QDialog*>("accountDialog");
    QVERIFY(dialog && dialog->isVisible());
    dialog->findChild<QLineEdit*>("oldPassword")->setText(QStringLiteral("test-password"));
    dialog->findChild<QLineEdit*>("newPassword")->setText(QStringLiteral("new-test-password"));
    auto* confirmation = dialog->findChild<QLineEdit*>("confirmPassword");
    confirmation->setText(QStringLiteral("mistyped"));
    auto* save = dialog->findChild<QPushButton*>("savePassword");
    QTest::mouseClick(save, Qt::LeftButton);
    QCOMPARE(dialog->findChild<QLabel*>("accountStatus")->text(), QStringLiteral("两次输入的密码不一致。"));
    QVERIFY(server.requestsFor("POST", "/api/auth/password").isEmpty());

    confirmation->setText(QStringLiteral("new-test-password"));
    QTest::mouseClick(save, Qt::LeftButton);
    QTRY_COMPARE(ui.loginStatus->text(), QStringLiteral("密码已更新，请重新登录。"));
    QVERIFY(ui.loginPage->isVisible());
    const auto requests = server.requestsFor("POST", "/api/auth/password");
    QCOMPARE(requests.size(), 1);
    const QJsonObject body{{"old_password", "test-password"}, {"new_password", "new-test-password"}};
    QCOMPARE(requests[0].body, body);
  }

  void verifiesPasswordAndBindsAnEmailWithItsCode()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openAccountAction("manageEmail");
    auto* dialog = ui.window.findChild<QDialog*>("accountDialog");
    QVERIFY(dialog && dialog->isVisible());
    auto* status = dialog->findChild<QLabel*>("accountStatus");
    auto* password = dialog->findChild<QLineEdit*>("verifyEmailPassword");
    auto* verify = dialog->findChild<QPushButton*>("verifyEmail");
    password->setText(QStringLiteral("wrong-password"));
    QTest::mouseClick(verify, Qt::LeftButton);
    QTRY_COMPARE(status->text(), QStringLiteral("当前密码错误。"));
    QVERIFY(ui.chatPage->isVisible());
    QVERIFY(!dialog->findChild<QLineEdit*>("newEmail"));
    password->setText(QStringLiteral("test-password"));
    QTest::mouseClick(verify, Qt::LeftButton);
    QTRY_VERIFY(dialog->findChild<QLineEdit*>("newEmail") != nullptr);
    auto* email = dialog->findChild<QLineEdit*>("newEmail");
    auto* code = dialog->findChild<QLineEdit*>("emailCode");
    auto* bind = dialog->findChild<QPushButton*>("bindEmail");
    email->setText(QStringLiteral(" fixture@example.test "));
    QTest::mouseClick(dialog->findChild<QPushButton*>("sendEmailCode"), Qt::LeftButton);
    QTRY_COMPARE(status->text(), QStringLiteral("验证码已发送，请查收邮件。"));
    code->setText(QStringLiteral("123"));
    QTest::mouseClick(bind, Qt::LeftButton);
    QCOMPARE(status->text(), QStringLiteral("请输入邮箱和六位验证码。"));
    QVERIFY(server.requestsFor("POST", "/api/auth/email/bind").isEmpty());
    code->setText(QStringLiteral("012345"));
    QTest::mouseClick(bind, Qt::LeftButton);
    QTRY_COMPARE(status->text(), QStringLiteral("邮箱已验证并绑定。"));
    QTRY_VERIFY(dialog->findChild<QPushButton*>("unbindEmail")->isVisible());
    const auto requests = server.requestsFor("POST", "/api/auth/email/bind");
    QCOMPARE(requests.size(), 1);
    const QJsonObject binding{{"email", "fixture@example.test"}, {"code", "012345"}};
    QCOMPARE(requests[0].body, binding);
    QCOMPARE(server.requestsFor("POST", "/api/auth/password/verify").size(), 2);
  }

  void revokesOnlyTheSelectedOtherDevice()
  {
    ChatService server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    TestWindow ui(server.url());
    ui.submit();
    QTRY_COMPARE(ui.history->count(), 1);
    ui.openAccountAction("manageDevices");
    auto* dialog = ui.window.findChild<QDialog*>("accountDialog");
    QVERIFY(dialog && dialog->isVisible());
    auto* devices = dialog->findChild<QListWidget*>("devicesList");
    auto* revoke = dialog->findChild<QPushButton*>("revokeDevice");
    QTRY_COMPARE(devices->count(), 2);
    QVERIFY(!revoke->isEnabled());
    QVERIFY(devices->item(0)->text().contains(QStringLiteral("当前设备")));
    devices->setCurrentRow(1);
    QVERIFY(revoke->isEnabled());
    const auto answer = [&](QMessageBox::StandardButton option) {
      QTimer::singleShot(0, dialog, [dialog, option] {
        auto* prompt = dialog->findChild<QMessageBox*>();
        if (prompt) prompt->button(option)->click();
      });
      QTest::mouseClick(revoke, Qt::LeftButton);
    };
    answer(QMessageBox::No);
    QVERIFY(server.requestsFor("POST", "/api/auth/sessions/revoke").isEmpty());
    answer(QMessageBox::Yes);
    QTRY_COMPARE(devices->count(), 1);
    QVERIFY(devices->item(0)->text().contains(QStringLiteral("当前设备")));
    QVERIFY(ui.chatPage->isVisible());
    const auto requests = server.requestsFor("POST", "/api/auth/sessions/revoke");
    QCOMPARE(requests.size(), 1);
    QCOMPARE(requests[0].body.value("session_id").toString(), QStringLiteral("other-device"));
  }

  void persistsThemeAfterReopeningTheWindow()
  {
    const QUrl server(QStringLiteral("http://127.0.0.1:53411"));
    QColor darkBackground;
    {
      TestWindow ui(server);
      auto* theme = ui.window.findChild<QPushButton*>("loginThemeButton");
      QVERIFY(theme);
      const auto lightBackground = ui.window.palette().color(QPalette::Window);
      QCOMPARE(theme->accessibleName(), QStringLiteral("切换深色模式"));
      QTest::mouseClick(theme, Qt::LeftButton);
      QCOMPARE(theme->accessibleName(), QStringLiteral("切换浅色模式"));
      darkBackground = ui.window.palette().color(QPalette::Window);
      QVERIFY(darkBackground != lightBackground);
    }
    TestWindow reopened(server);
    auto* theme = reopened.window.findChild<QPushButton*>("loginThemeButton");
    QVERIFY(theme);
    QCOMPARE(theme->accessibleName(), QStringLiteral("切换浅色模式"));
    QCOMPARE(reopened.window.palette().color(QPalette::Window), darkBackground);
    QTest::mouseClick(theme, Qt::LeftButton);
    QCOMPARE(theme->accessibleName(), QStringLiteral("切换深色模式"));
  }

private:
  QTemporaryDir settings_;
};

}  // namespace

QTEST_MAIN(ChatWindowTest)
#include "chat_window_integration_test.moc"
