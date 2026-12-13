#include "ChatApi.hpp"
#include "ChatTranscript.hpp"
#include "ClientConfig.hpp"
#include "ConversationList.hpp"
#include "ModelPicker.hpp"
#include "ReasoningPane.hpp"
#include "SseReader.hpp"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QtTest>

namespace {

class ChatComponentsTest : public QObject {
  Q_OBJECT

private slots:
  void validatesServerOrigin_data()
  {
    QTest::addColumn<QString>("input");
    QTest::addColumn<QString>("origin");
    QTest::newRow("http") << QStringLiteral("http://127.0.0.1:53411") << QStringLiteral("http://127.0.0.1:53411");
    QTest::newRow("trimmed-https") << QStringLiteral(" https://example.test/ ") << QStringLiteral("https://example.test");
    QTest::newRow("ipv6") << QStringLiteral("http://[::1]:53411/") << QStringLiteral("http://[::1]:53411");
    QTest::newRow("empty") << QString{} << QString{};
    QTest::newRow("missing-scheme") << QStringLiteral("example.test") << QString{};
    QTest::newRow("missing-host") << QStringLiteral("https:///") << QString{};
    QTest::newRow("foreign-scheme") << QStringLiteral("file:///tmp/chat") << QString{};
    QTest::newRow("credentials") << QStringLiteral("https://user:secret@example.test") << QString{};
    QTest::newRow("path") << QStringLiteral("https://example.test/chat/") << QString{};
    QTest::newRow("query") << QStringLiteral("https://example.test/?q=1") << QString{};
    QTest::newRow("fragment") << QStringLiteral("https://example.test/#root") << QString{};
    QTest::newRow("invalid-port") << QStringLiteral("https://example.test:65536") << QString{};
  }

  void validatesServerOrigin()
  {
    QFETCH(QString, input);
    QFETCH(QString, origin);
    QCOMPARE(ClientConfig::serverUrl(input), QUrl(origin));
  }

  void loadsExplicitClientConfig_data()
  {
    QTest::addColumn<QByteArray>("contents");
    QTest::addColumn<QString>("server");
    QTest::addColumn<QString>("error");
    QTest::newRow("valid") << QByteArray("{\"server_url\":\"https://chat.example.test/\"}")
                           << QStringLiteral("https://chat.example.test") << QString{};
    const auto badJson = QStringLiteral("配置文件必须包含一个有效的 JSON 对象。");
    QTest::newRow("bad-json") << QByteArray("{") << QString{} << badJson;
    QTest::newRow("array") << QByteArray("[]") << QString{} << badJson;
    const auto badOrigin = QStringLiteral("请将配置中的 server_url 设为服务器的 HTTP 或 HTTPS 地址。");
    QTest::newRow("missing-url") << QByteArray("{}") << QString{} << badOrigin;
    QTest::newRow("numeric-url") << QByteArray("{\"server_url\":42}") << QString{} << badOrigin;
    QTest::newRow("invalid-url") << QByteArray("{\"server_url\":\"https://example.test/chat\"}")
                                 << QString{} << badOrigin;
  }

  void loadsExplicitClientConfig()
  {
    QFETCH(QByteArray, contents);
    QFETCH(QString, server);
    QFETCH(QString, error);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QFile file(directory.filePath("config.json"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(contents), contents.size());
    file.close();

    const auto config = ClientConfig::load(file.fileName());
    QCOMPARE(config.path, file.fileName());
    QCOMPARE(config.server, QUrl(server));
    QCOMPARE(config.error, error);
  }

  void reportsMissingExplicitConfig()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath("missing.json");
    const auto config = ClientConfig::load(path);
    QCOMPARE(config.path, path);
    QVERIFY(config.server.isEmpty());
    QVERIFY(config.error.startsWith(QStringLiteral("无法读取配置文件。")));
    QVERIFY(!QFileInfo::exists(path));
  }

  void recognizesEndedSessions_data()
  {
    QTest::addColumn<int>("status");
    QTest::addColumn<QString>("code");
    QTest::addColumn<bool>("ended");
    QTest::newRow("expired") << 401 << QStringLiteral("unauthenticated") << true;
    QTest::newRow("replaced") << 409 << QStringLiteral("session_changed") << true;
    QTest::newRow("request-running") << 409 << QStringLiteral("chat_request_in_progress") << false;
    QTest::newRow("credential-required") << 403 << QStringLiteral("chat_credential_required") << false;
    QTest::newRow("network") << 0 << QString{} << false;
  }

  void recognizesEndedSessions()
  {
    QFETCH(int, status);
    QFETCH(QString, code);
    QFETCH(bool, ended);
    ApiResponse response;
    response.status = status;
    response.data.insert("code", code);
    QCOMPARE(response.sessionEnded(), ended);
  }

  void parsesEverySplitOfAUnicodeStream()
  {
    const auto delta = QStringLiteral("{\"text\":\"汉字🙂\"}").toUtf8();
    const QByteArray wire = ": connected\r\n\r\nevent: meta\r\ndata: {\"id\":1}\r\n\r\n"
        "event: delta\r\ndata: " + delta + "\r\n\r\nevent: done\ndata: {}\n\n";
    const QList<QPair<QByteArray, QByteArray>> expected{{"meta", "{\"id\":1}"}, {"delta", delta}, {"done", "{}"}};
    for (qsizetype split = 0; split <= wire.size(); ++split) {
      SseReader reader;
      QList<QPair<QByteArray, QByteArray>> events;
      const auto collect = [&events](const QByteArray& name, const QByteArray& data) { events.append({name, data}); };
      reader.feed(wire.first(split), collect);
      reader.feed(wire.sliced(split), collect);
      QCOMPARE(events, expected);
    }
  }

  void skipsCommentsAndWaitsForCompleteEvents()
  {
    SseReader reader;
    QList<QPair<QByteArray, QByteArray>> events;
    const auto collect = [&events](const QByteArray& name, const QByteArray& data) { events.append({name, data}); };
    reader.feed(": keep-alive\nunknown: ignore\nevent: stale\n\n", collect);
    reader.feed("event: delta\r\ndata: first\r\ndata:  second\r\n", collect);
    QVERIFY(events.isEmpty());
    reader.feed("\r\ndata: {}\n\nevent: error\ndata: {\"error\":\"late\"}\n", collect);
    QCOMPARE(events.size(), 2);
    QCOMPARE(events[0].first, QByteArray("delta"));
    QCOMPARE(events[0].second, QByteArray("first\n second"));
    QVERIFY(events[1].first.isEmpty());
    QCOMPARE(events[1].second, QByteArray("{}"));
    reader.feed("\n", collect);
    QCOMPARE(events.size(), 3);
    QCOMPARE(events[2].first, QByteArray("error"));
    QCOMPARE(events[2].second, QByteArray("{\"error\":\"late\"}"));
  }

  void readsLongStreamLinesInSmallChunks()
  {
    const QByteArray payload = "{\"text\":\"" + QByteArray(100'000, 'x') + "\"}";
    const QByteArray wire = "event: delta\ndata: " + payload + "\n\n";
    SseReader reader;
    int events = 0;
    const auto collect = [&](const QByteArray& name, const QByteArray& data) {
      QCOMPARE(name, QByteArray("delta"));
      QCOMPARE(data, payload);
      ++events;
    };
    for (qsizetype offset = 0; offset < wire.size() - 1; offset += 113) {
      reader.feed(wire.mid(offset, qMin<qsizetype>(113, wire.size() - 1 - offset)), collect);
    }
    QCOMPARE(events, 0);
    reader.feed("\n", collect);
    QCOMPARE(events, 1);
  }

  void restoresSupportedModelChoices_data()
  {
    QTest::addColumn<QString>("provider");
    QTest::addColumn<QString>("model");
    QTest::addColumn<QString>("effort");
    QTest::addColumn<QString>("expectedProvider");
    QTest::addColumn<QString>("expectedEffort");
    QTest::newRow("matching-provider") << QStringLiteral("second") << QStringLiteral("shared") << QStringLiteral("max")
                                       << QStringLiteral("second") << QStringLiteral("max");
    QTest::newRow("unsupported-effort") << QStringLiteral("second") << QStringLiteral("shared") << QStringLiteral("low")
                                        << QStringLiteral("second") << QStringLiteral("high");
    QTest::newRow("unknown-provider") << QStringLiteral("missing") << QStringLiteral("shared") << QStringLiteral("max")
                                       << QStringLiteral("first") << QString{};
    QTest::newRow("unknown-model") << QStringLiteral("second") << QStringLiteral("missing") << QStringLiteral("max")
                                    << QStringLiteral("first") << QString{};
  }

  void restoresSupportedModelChoices()
  {
    QFETCH(QString, provider);
    QFETCH(QString, model);
    QFETCH(QString, effort);
    QFETCH(QString, expectedProvider);
    QFETCH(QString, expectedEffort);
    ModelPicker picker;
    picker.setModels({QJsonObject{{"model", "bad"}}, QJsonObject{{"provider", "first"}, {"model", "shared"}},
                      QJsonObject{{"provider", "second"}, {"model", "shared"},
                                  {"reasoning_efforts", QJsonArray{"low", "high", "high", "max"}}}});
    QVERIFY(picker.hasModels());
    picker.setSelection({provider, model, effort});
    QCOMPARE(picker.selection().provider, expectedProvider);
    QCOMPARE(picker.selection().model, QStringLiteral("shared"));
    QCOMPARE(picker.selection().reasoningEffort, expectedEffort);
    picker.setModels({QJsonObject{{"provider", "invalid"}}});
    QVERIFY(!picker.hasModels());
    QVERIFY(picker.selection().model.isEmpty());
  }

  void sortsHistoryByTimestampAndNumericId()
  {
    ConversationList list;
    list.upsert("100", "Older", 1);
    list.upsert("2", "Second", 2);
    list.upsert("11", "First", 2);
    list.upsert("2", "Updated second", 2);
    list.sortItems(Qt::DescendingOrder);
    QCOMPARE(list.count(), 3);
    QCOMPARE(list.item(0)->text(), QStringLiteral("First"));
    QCOMPARE(list.item(1)->text(), QStringLiteral("Updated second"));
    QCOMPARE(list.item(2)->text(), QStringLiteral("Older"));
    QVERIFY(list.findConversation("2") == list.item(1));
  }

  void rendersMarkdownAndLeavesUserTextLiteral()
  {
    ChatTranscript user;
    QTextCursor userCursor(user.document());
    const auto text = QStringLiteral("**保持原文**\n# 第二行🙂");
    user.insertUserMessage(userCursor, text, QTextCharFormat{});
    QVERIFY(user.toPlainText().contains(text));

    ChatTranscript assistant;
    QTextCursor assistantCursor(assistant.document());
    assistant.insertAssistantMarkdown(assistantCursor, QStringLiteral("# 标题\n\n**正文**与[文档](https://example.test/help)"));
    const auto* document = assistant.document();
    QCOMPARE(document->begin().blockFormat().headingLevel(), 1);
    QVERIFY(assistant.toPlainText().contains(QStringLiteral("正文与文档")));
    const auto emphasis = document->find(QStringLiteral("正文"));
    QVERIFY(!emphasis.isNull());
    QVERIFY(emphasis.charFormat().fontWeight() >= QFont::Bold);
    const auto link = document->find(QStringLiteral("文档"));
    QVERIFY(!link.isNull());
    QCOMPARE(link.charFormat().anchorHref(), QStringLiteral("https://example.test/help"));
  }

  void keepsTextOfNonWebLinksWithoutActivatingThem()
  {
    ChatTranscript transcript;
    QTextCursor cursor(transcript.document());
    transcript.insertAssistantMarkdown(cursor,
        QStringLiteral("[普通文字](chat-copy:fixture) [邮件](mailto:example@example.test)"));
    const auto* document = transcript.document();
    const auto text = document->find(QStringLiteral("普通文字"));
    QVERIFY(!text.isNull());
    QVERIFY(!text.charFormat().isAnchor());
    const auto mail = document->find(QStringLiteral("邮件"));
    QVERIFY(!mail.isNull());
    QCOMPARE(mail.charFormat().anchorHref(), QStringLiteral("mailto:example@example.test"));
  }

  void expandsLiveReasoningAndReopensTheSavedContent()
  {
    QWidget parent;
    bool expanded = false;
    const auto prefix = QStringLiteral("分析第一步。");
    const auto delta = QStringLiteral("这是第二步🙂。");
    const auto complete = prefix + delta;
    ReasoningPane pane(&parent, [&expanded] { expanded = !expanded; }, [] {});
    parent.show();
    auto* toggle = pane.findChild<QPushButton*>("reasoningToggle");
    QVERIFY(toggle);
    pane.updateContent(QStringLiteral("正在思考"), prefix, expanded, true);
    QVERIFY(!pane.findChild<QTextBrowser*>("reasoningContent"));
    QTest::keyClick(toggle, Qt::Key_Return);
    QVERIFY(expanded);
    pane.updateContent(QStringLiteral("正在思考"), prefix, expanded, true);
    auto* body = pane.findChild<QTextBrowser*>("reasoningContent");
    QVERIFY(body && body->isVisible());
    QVERIFY(body->toPlainText().contains(prefix));
    pane.appendDelta(delta);
    QTRY_VERIFY(body->toPlainText().contains(complete));

    QTest::mouseClick(toggle, Qt::LeftButton);
    QVERIFY(!expanded);
    pane.updateContent(QStringLiteral("思考过程"), complete, expanded, false);
    QVERIFY(!body->isVisible());
    QTest::keyClick(toggle, Qt::Key_Return);
    QVERIFY(expanded);
    pane.updateContent(QStringLiteral("思考过程"), complete, expanded, false);
    QVERIFY(body->isVisible());
    QCOMPARE(body->toPlainText().count(complete), 1);
  }
};

}  // namespace

QTEST_MAIN(ChatComponentsTest)
#include "chat_components_qtest.moc"
