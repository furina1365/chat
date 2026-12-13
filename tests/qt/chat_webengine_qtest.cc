#include "ClientConfig.hpp"
#include "WebChatWindow.hpp"
#include "chat_service_fixture.hpp"
#include "web_view_fixture.hpp"

#include <QAbstractButton>
#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QScopeGuard>
#include <QSettings>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QWebEnginePage>
#include <QWebEngineProfile>
#include <QWebEngineSettings>
#include <QWebEngineView>
#include <QtTest>

namespace {

using qt_test::clickElement;
using qt_test::evaluate;

void login(QWebEngineView& view)
{
  const auto run = [&](const QString& js) { return evaluate(*view.page(), js); };
  QTRY_VERIFY_WITH_TIMEOUT(run("document.querySelector('#landing-login')?.offsetHeight > 0").toBool(), 10000);
  run("document.querySelector('#landing-login').click()");
  QTRY_VERIFY(run("document.querySelector('#auth-dialog').open && !document.querySelector('#auth-submit').disabled").toBool());
  run(R"JS(
    document.querySelector('#auth-identifier').value = 'demo_user';
    document.querySelector('#auth-password').value = 'test-password';
    document.querySelector('#auth-form').requestSubmit();
  )JS");
  QTRY_VERIFY(run("document.querySelector('#model-select:enabled')?.offsetHeight > 0").toBool());
}

class ChatWebEngineTest : public QObject {
  Q_OBJECT

  QTemporaryDir storage_;
  QHash<QByteArray, qt_test::ChatService::Asset> assets_;
  QUrl externalLink_;

public slots:
  void captureLink(const QUrl& url) { externalLink_ = url; }

private slots:
  void initTestCase()
  {
    QVERIFY(storage_.isValid());
    qputenv("XDG_CONFIG_HOME", storage_.filePath("config").toUtf8());
    qputenv("XDG_DATA_HOME", storage_.filePath("data").toUtf8());
    qputenv("XDG_CACHE_HOME", storage_.filePath("cache").toUtf8());
    QCoreApplication::setOrganizationName("Chat Qt tests");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, storage_.path());
    const auto index = QFINDTESTDATA("../../frontend/index.html");
    QVERIFY(!index.isEmpty());
    const auto root = QFileInfo(index).dir();
    QHash<QByteArray, QByteArray> files{
        {"/index.html", "text/html; charset=utf-8"}, {"/src/styles.css", "text/css"},
        {"/src/library-tools.css", "text/css"}, {"/vendor/katex.css", "text/css"},
        {"/vendor/markdown.js", "text/javascript"}, {"/src/app.js", "text/javascript"},
        {"/assets/coast-day.webp", "image/webp"},
        {"/assets/coast-day-sm.webp", "image/webp"},
        {"/assets/coast-night.webp", "image/webp"},
        {"/assets/coast-night-sm.webp", "image/webp"},
        {"/favicon.svg", "image/svg+xml"}};
    const QDir fonts(root.filePath("vendor/fonts"));
    for (const auto& font : fonts.entryList({"KaTeX_*.woff2"}, QDir::Files))
      files.insert("/vendor/fonts/" + font.toUtf8(), "font/woff2");
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
      QFile file(root.filePath(QString::fromLatin1(it.key().mid(1))));
      QVERIFY2(file.open(QFile::ReadOnly), qPrintable(file.fileName()));
      assets_.insert(it.key(), {it.value(), file.readAll()});
    }
    assets_.insert("/", assets_.value("/index.html"));
    assets_.insert("/c/42", assets_.value("/index.html"));
    assets_.insert("/c/43", assets_.value("/index.html"));
  }

#ifdef Q_OS_LINUX
  void createsDefaultConfigurationOnlyOnce()
  {
    const auto path = storage_.filePath("config/chat-qt/config.json");
    QVERIFY(!QFileInfo::exists(path));
    const auto first = ClientConfig::load();
    QCOMPARE(first.path, path);
    QCOMPARE(first.server, QUrl("http://127.0.0.1:53411"));
    QCOMPARE(ClientConfig::load(path).server, first.server);

    QFile config(path);
    QVERIFY(config.open(QIODevice::WriteOnly));
    const QByteArray custom = R"({"server_url":"https://chat.example.test"})";
    QCOMPARE(config.write(custom), custom.size());
    config.close();
    QCOMPARE(ClientConfig::load().server, QUrl("https://chat.example.test"));
  }
#endif

  void launchesClient_data()
  {
    QTest::addColumn<bool>("explicitConfig");
#ifdef Q_OS_LINUX
    QTest::newRow("xdg-config") << false;
#endif
    QTest::newRow("explicit-config") << true;
  }

  void launchesClient()
  {
    QFETCH(bool, explicitConfig);
    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    QTemporaryDir home;
    QVERIFY(home.isValid());
    QVERIFY(QDir(home.path()).mkpath("config/chat-qt"));
    QFile config(home.filePath(explicitConfig ? "custom config.json" : "config/chat-qt/config.json"));
    QVERIFY(config.open(QIODevice::WriteOnly));
    const auto json = QJsonDocument(QJsonObject{{"server_url", service.url().toString()}}).toJson();
    QCOMPARE(config.write(json), json.size());
    config.close();

    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("HOME", home.path());
    env.insert("XDG_CONFIG_HOME", home.filePath("config"));
    env.insert("XDG_DATA_HOME", home.filePath("data"));
    env.insert("XDG_CACHE_HOME", home.filePath("cache"));
    QProcess client;
    client.setWorkingDirectory(home.path());
    client.setProcessEnvironment(env);
    client.setProcessChannelMode(QProcess::ForwardedChannels);
    QStringList args;
    if (explicitConfig) args << "--config" << config.fileName();
    client.start(qEnvironmentVariable("CHAT_QT_TEST_EXECUTABLE", CHAT_QT_BUILT_EXECUTABLE), args);
    QVERIFY2(client.waitForStarted(), qPrintable(client.errorString()));
    const auto cleanup = qScopeGuard([&] {
      if (client.state() == QProcess::NotRunning) return;
      client.terminate();
      if (!client.waitForFinished(3000)) {
        client.kill();
        client.waitForFinished();
      }
    });

    QTRY_VERIFY_WITH_TIMEOUT(client.state() == QProcess::NotRunning ||
        (!service.requestsFor("GET", "/api/auth/me").isEmpty() &&
         !service.requestsFor("GET", "/assets/coast-day.webp").isEmpty()), 15000);
    QCOMPARE(client.state(), QProcess::Running);
    QCOMPARE(service.requestsFor("GET", "/").size(), 1);
    QCOMPARE(service.requestsFor("GET", "/src/app.js").size(), 1);
    QCOMPARE(service.requestsFor("GET", "/src/styles.css").size(), 1);
    QVERIFY(service.requestsFor("GET", "/vendor/markdown.js").isEmpty());
  }

  void reloadsCorrectedConfiguration()
  {
    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    QFile config(storage_.filePath("server.json"));
    QVERIFY(config.open(QIODevice::WriteOnly));
    QCOMPARE(config.write("{}"), 2);
    config.close();
    WebChatWindow window(ClientConfig::load(config.fileName()));
    window.show();
    auto* retry = window.findChild<QAbstractButton*>("retryButton");
    auto* open = window.findChild<QAbstractButton*>("openConfigButton");
    QVERIFY(retry && retry->isVisible());
    QVERIFY(open && open->isVisible());
    QVERIFY(config.open(QIODevice::WriteOnly));
    const auto json = QJsonDocument(QJsonObject{{"server_url", service.url().toString()}}).toJson();
    QCOMPARE(config.write(json), json.size());
    config.close();
    QTest::mouseClick(retry, Qt::LeftButton);
    QTRY_COMPARE_WITH_TIMEOUT(service.requestsFor("GET", "/").size(), 1, 10000);
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    QTRY_VERIFY(view->isVisible());
    QTRY_VERIFY(evaluate(*view->page(), "document.querySelector('#landing-login')?.offsetHeight > 0").toBool());
  }

  void retriesAfterServerStarts()
  {
    // Reserve a loopback port without listening so that the first connection is refused.
    QTcpSocket reservation;
    QVERIFY(reservation.bind(QHostAddress::LocalHost, 0, QAbstractSocket::DontShareAddress));
    const auto port = reservation.localPort();
    const auto origin = QStringLiteral("http://127.0.0.1:%1").arg(port);
    QFile config(storage_.filePath("offline.json"));
    QVERIFY(config.open(QIODevice::WriteOnly));
    const auto json = QJsonDocument(QJsonObject{{"server_url", origin}}).toJson();
    QCOMPARE(config.write(json), json.size());
    config.close();
    const auto settings = ClientConfig::load(config.fileName());
    QCOMPARE(settings.server, QUrl(origin));
    QVERIFY(settings.error.isEmpty());

    qt_test::ChatService service;
    service.assets = assets_;
    WebChatWindow window(settings);
    window.show();
    auto* retry = window.findChild<QAbstractButton*>("retryButton");
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(retry && view);
    QTRY_VERIFY_WITH_TIMEOUT(retry->isVisible(), 10000);
    QVERIFY(!view->isVisible());
    reservation.close();
    QVERIFY(service.listen(QHostAddress::LocalHost, port));
    QTest::mouseClick(retry, Qt::LeftButton);
    QTRY_COMPARE_WITH_TIMEOUT(service.requestsFor("GET", "/").size(), 1, 10000);
    QTRY_VERIFY(view->isVisible() && !retry->isVisible());
    QTRY_VERIFY(evaluate(*view->page(), "document.querySelector('#landing-login')?.offsetHeight > 0").toBool());
  }

  void blocksCrossOriginRedirects()
  {
    qt_test::ChatService other;
    QVERIFY(other.listen(QHostAddress::LocalHost));
    qt_test::ChatService service;
    service.assets = assets_;
    service.redirectTarget = other.url().resolved(QUrl("/elsewhere"));
    QVERIFY(service.listen(QHostAddress::LocalHost));
    externalLink_.clear();
    QDesktopServices::setUrlHandler("http", this, "captureLink");
    const auto reset = qScopeGuard([] { QDesktopServices::unsetUrlHandler("http"); });

    WebChatWindow window(ClientConfig{{}, service.url(), {}});
    window.show();
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    QTRY_VERIFY_WITH_TIMEOUT(evaluate(*view->page(), "document.querySelector('#landing-login')?.offsetHeight > 0").toBool(), 10000);
    QTRY_VERIFY(!view->page()->isLoading());
    QSignalSpy finished(view, &QWebEngineView::loadFinished);
    evaluate(*view->page(), "location.assign('/redirect')");
    QTRY_COMPARE(service.requestsFor("GET", "/redirect").size(), 1);
    QTRY_VERIFY(!finished.isEmpty() && !finished.constLast().at(0).toBool());
    QCOMPARE(evaluate(*view->page(), "location.origin").toString(), service.url().toString());
    QVERIFY(other.requests.isEmpty());
    QVERIFY(externalLink_.isEmpty());
  }

  void opensHomeAndRestoresTheme_data()
  {
    QTest::addColumn<bool>("legacyDark");
    QTest::newRow("fresh-install") << false;
    QTest::newRow("native-dark-preference") << true;
  }

  void opensHomeAndRestoresTheme()
  {
    QFETCH(bool, legacyDark);
    QSettings().setValue("appearance/dark", legacyDark);
    const auto reset = qScopeGuard([] { QSettings().remove("appearance/dark"); });
    const QByteArray day = "/assets/coast-day.webp";
    const QByteArray night = "/assets/coast-night.webp";
    const auto initialArt = legacyDark ? night : day;
    const auto selectedArt = legacyDark ? day : night;
    const QString initialTheme = legacyDark ? "dark" : "light";
    const QString selectedTheme = legacyDark ? "light" : "dark";

    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    const ClientConfig config{{}, service.url(), {}};
    const auto theme = QStringLiteral("document.documentElement.dataset.theme");
    {
      WebChatWindow window(config);
      window.resize(1200, 800);
      window.show();
      auto* view = window.findChild<QWebEngineView*>();
      QVERIFY(view);
      QCOMPARE(view->page()->profile()->persistentCookiesPolicy(), QWebEngineProfile::NoPersistentCookies);
      QTRY_COMPARE_WITH_TIMEOUT(service.requestsFor("GET", initialArt).size(), 1, 10000);
      QCOMPARE(evaluate(*view->page(), theme).toString(), initialTheme);
      QVERIFY(evaluate(*view->page(), "document.querySelector('#landing-prompt').offsetHeight > 0").toBool());
      QVERIFY(service.requestsFor("GET", selectedArt).isEmpty());
      QVERIFY(service.requestsFor("GET", "/assets/coast-day-sm.webp").isEmpty());
      QVERIFY(service.requestsFor("GET", "/assets/coast-night-sm.webp").isEmpty());
      QVERIFY(service.requestsFor("GET", "/vendor/markdown.js").isEmpty());
      QVERIFY(service.requestsFor("GET", "/vendor/katex.css").isEmpty());
      evaluate(*view->page(), "document.querySelector('#auth-theme-toggle').click()");
      QTRY_COMPARE(service.requestsFor("GET", selectedArt).size(), 1);
      QCOMPARE(evaluate(*view->page(), theme).toString(), selectedTheme);
    }
    WebChatWindow reopened(config);
    reopened.resize(1200, 800);
    reopened.show();
    auto* view = reopened.findChild<QWebEngineView*>();
    QVERIFY(view);
    QTRY_COMPARE_WITH_TIMEOUT(evaluate(*view->page(), theme).toString(), selectedTheme, 10000);
    QTRY_VERIFY(evaluate(*view->page(), "document.querySelector('#landing-login')?.offsetHeight > 0").toBool());
    QCOMPARE(service.requestsFor("GET", initialArt).size(), 1);
  }

  void opensProjectLinkInSystemBrowser()
  {
    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    QDesktopServices::setUrlHandler("https", this, "captureLink");
    const auto reset = qScopeGuard([] { QDesktopServices::unsetUrlHandler("https"); });
    WebChatWindow window(ClientConfig{{}, service.url(), {}});
    window.resize(1200, 800);
    window.show();
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    QTRY_VERIFY_WITH_TIMEOUT(evaluate(*view->page(), "document.querySelector('#landing-github')?.offsetHeight > 0").toBool(), 10000);
    clickElement(view, "#landing-github");
    QTRY_COMPARE(externalLink_, QUrl("https://github.com/furina1365/chat"));
    QCOMPARE(view->url(), service.url().resolved(QUrl("/")));
  }

  void rendersWebDemoWithMathAndHighlighting()
  {
    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    WebChatWindow window(ClientConfig{{}, service.url(), {}});
    window.show();
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    const auto run = [&](const QString& js) { return evaluate(*view->page(), js); };
    QTRY_VERIFY_WITH_TIMEOUT(run("document.querySelector('#landing-examples [data-demo-scene=reasoning]')?.offsetHeight > 0").toBool(), 10000);
    run("document.querySelector('#landing-examples [data-demo-scene=reasoning]').click()");
    QTRY_VERIFY(run("document.querySelector('.demo-assistant .katex-display .mfrac')?.offsetHeight > 0").toBool());
    QTRY_VERIFY(run("[...document.fonts].some(f => f.family === 'KaTeX_Main' && f.status === 'loaded')").toBool());
    QVERIFY(run("document.querySelector('.demo-assistant pre code .hljs-keyword')?.offsetHeight > 0").toBool());
    QCOMPARE(service.requestsFor("GET", "/vendor/katex.css").size(), 1);
    QCOMPARE(service.requestsFor("GET", "/vendor/markdown.js").size(), 1);
    QVERIFY(service.requestsFor("POST", "/api/chat").isEmpty());
  }

  void restoresDraftsAndSelectedVersion()
  {
    qt_test::ChatService service;
    service.assets = assets_;
    service.showReplyVersions = true;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    WebChatWindow window(ClientConfig{{}, service.url(), {}});
    window.show();
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    login(*view);
    const auto run = [&](const QString& js) { return evaluate(*view->page(), js); };
    QTRY_VERIFY(run("document.querySelector('.conversation-link')?.offsetHeight > 0").toBool());
    run("document.querySelector('.conversation-link').click()");
    QTRY_VERIFY(run("!!document.querySelector('.reply-version-next:enabled')").toBool());
    QCOMPARE(view->url().path(), QStringLiteral("/c/42"));
    QCOMPARE(run("document.querySelector('#model-select').title").toString(), QStringLiteral("test / large · Max"));
    run("document.querySelector('.reply-version-next').click()");
    const auto answer = QStringLiteral("document.querySelector('#messages .assistant .message-content')?.textContent.trim()");
    QTRY_COMPARE(run(answer).toString(), QStringLiteral("另一版历史回答"));
    const auto selected = service.requestsFor("POST", "/api/conversation/select");
    QCOMPARE(selected.size(), 1);
    QCOMPARE(selected.first().body.value("message_id").toString(), QStringLiteral("93"));
    run(R"JS(
      const field = document.querySelector('#prompt');
      field.value = '未发送的草稿';
      field.dispatchEvent(new Event('input', { bubbles: true }));
      document.querySelector('#new-chat').click();
    )JS");
    QVERIFY(run("document.querySelector('#prompt').value === '' && location.pathname === '/'").toBool());
    run("document.querySelector('.conversation-link').click()");
    const auto draft = QStringLiteral("document.querySelector('#prompt:enabled')?.value");
    QTRY_COMPARE(run(draft).toString(), QStringLiteral("未发送的草稿"));
    QTRY_COMPARE(view->url().path(), QStringLiteral("/c/42"));
    view->reload();
    QTRY_COMPARE(service.requestsFor("GET", "/c/42").size(), 1);
    QTRY_COMPARE(service.requestsFor("GET", "/api/conversation").size(), 3);
    QTRY_COMPARE(run(draft).toString(), QStringLiteral("未发送的草稿"));
    QCOMPARE(run(answer).toString(), QStringLiteral("另一版历史回答"));
    QVERIFY(service.requestsFor("POST", "/api/chat").isEmpty());
  }

  void recoversStreamAfterStopOrMissingTerminal_data()
  {
    QTest::addColumn<bool>("stop");
    QTest::newRow("user-stop") << true;
    QTest::newRow("missing-done") << false;
  }

  void recoversStreamAfterStopOrMissingTerminal()
  {
    QFETCH(bool, stop);
    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    WebChatWindow window(ClientConfig{{}, service.url(), {}});
    window.show();
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    login(*view);
    const auto run = [&](const QString& js) { return evaluate(*view->page(), js); };
    run(R"JS(
      const field = document.querySelector('#prompt');
      field.value = '流式回复';
      field.dispatchEvent(new Event('input', { bubbles: true }));
      document.querySelector('#send').click();
    )JS");
    QTRY_COMPARE(run("document.querySelector('.assistant.streaming .message-content')?.textContent.trim()").toString(),
                 qt_test::kPartialReply);
    if (stop) {
      run("document.querySelector('#stop').click()");
    } else {
      service.sendFinalDelta();
      service.finishReply(false);
    }
    QTRY_COMPARE(service.requestsFor("GET", "/api/conversation").size(), 1);
    const auto expected = stop ? qt_test::kPartialReply : qt_test::kPartialReply + qt_test::kFinalDelta;
    QTRY_COMPARE(run("document.querySelector('#messages[aria-busy=false] .assistant .message-content')?.textContent.trim()").toString(),
                 expected);
    QVERIFY(run("document.querySelector('#stop').hidden && !document.querySelector('#prompt').disabled").toBool());
    const auto chats = service.requestsFor("POST", "/api/chat");
    QCOMPARE(chats.size(), 1);
    const auto stops = service.requestsFor("POST", "/api/chat/stop");
    QCOMPARE(stops.size(), stop ? 1 : 0);
    if (stop) {
      QCOMPARE(stops.first().body.value("request_id"), chats.first().body.value("request_id"));
      QCOMPARE(stops.first().body.value("conversation_id").toString(), QStringLiteral("43"));
      QCOMPARE(run("document.querySelector('.assistant .truncated-note')?.textContent").toString(), QStringLiteral("生成已停止。"));
    } else {
      QVERIFY(run("!document.querySelector('.truncated-note, #status.error')").toBool());
    }
  }

  void opensLibraryAndReturnsToDraft()
  {
    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    WebChatWindow window(ClientConfig{{}, service.url(), {}});
    window.show();
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    login(*view);
    const auto run = [&](const QString& js) { return evaluate(*view->page(), js); };
    run(R"JS(
      const field = document.querySelector('#prompt');
      field.value = '待补充资料';
      field.dispatchEvent(new Event('input', { bubbles: true }));
      document.querySelector('#open-library').click();
    )JS");
    QTRY_COMPARE(run("document.querySelector('.library-item-preview')?.textContent").toString(), QStringLiteral("会议纪要"));
    window.resize(360, 720);
    QTRY_COMPARE(run("window.innerWidth").toInt(), 360);
    QVERIFY(run(R"JS(
      (() => {
        const scroll = document.querySelector('#library-scroll');
        const name = document.querySelector('.library-item-preview');
        const actions = document.querySelector('#library-item-list .library-item-actions');
        return scroll.scrollWidth === scroll.clientWidth && name.offsetWidth > 0 &&
               actions.getBoundingClientRect().right <= innerWidth;
      })()
    )JS").toBool());
    run("document.querySelector('.library-item-preview').click()");
    QTRY_COMPARE(run("document.querySelector('#library-preview-dialog[open] #library-preview-content')?.textContent").toString(),
                 QStringLiteral("会议\n记录"));
    run("document.querySelector('#library-preview-dialog [data-library-close]').click(); document.querySelector('#close-library').click()");
    QTRY_VERIFY(run("document.querySelector('#prompt')?.offsetHeight > 0 && document.querySelector('#library-page').hidden").toBool());
    QCOMPARE(run("document.querySelector('#prompt').value").toString(), QStringLiteral("待补充资料"));
    QVERIFY(service.requestsFor("POST", "/api/chat").isEmpty());
  }

  void requiresLoginAfterSessionChanges_data()
  {
    QTest::addColumn<int>("status");
    QTest::addColumn<QString>("message");
    QTest::newRow("expired") << 401 << QStringLiteral("登录已过期，请重新登录。");
    QTest::newRow("replaced") << 409 << QStringLiteral("登录会话已变化，请刷新页面以使用当前账号。");
  }

  void requiresLoginAfterSessionChanges()
  {
    QFETCH(int, status);
    QFETCH(QString, message);
    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    WebChatWindow window(ClientConfig{{}, service.url(), {}});
    window.show();
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    login(*view);
    const auto run = [&](const QString& js) { return evaluate(*view->page(), js); };
    run(R"JS(
      const field = document.querySelector('#prompt');
      field.value = '上个会话的草稿';
      field.dispatchEvent(new Event('input', { bubbles: true }));
    )JS");
    service.modelsSessionError = status;
    view->reload();
    QTRY_COMPARE(run("document.querySelector('#auth-dialog[open] #auth-status')?.textContent").toString(), message);
    QVERIFY(run("document.querySelector('.app-shell').hidden && document.querySelector('#prompt').value === ''").toBool());
    QVERIFY(run("!Object.keys(sessionStorage).some(key => key.startsWith('chat:draft:'))").toBool());
    QVERIFY(service.requestsFor("POST", "/api/chat").isEmpty());
  }

  void runsWebFrontendAgainstSameOriginService()
  {
    qt_test::ChatService service;
    service.assets = assets_;
    QVERIFY(service.listen(QHostAddress::LocalHost));
    WebChatWindow window(ClientConfig{{}, service.url(), {}});
    window.resize(1200, 800);
    window.show();
    auto* view = window.findChild<QWebEngineView*>();
    QVERIFY(view);
    const auto run = [&](const QString& js) { return evaluate(*view->page(), js); };
    login(*view);
    run("document.querySelector('#model-select').click()");
    QTRY_VERIFY(run("document.querySelector('.model-option')?.offsetHeight > 0").toBool());
    run(R"JS(
      document.querySelector('.model-option').click();
      const promptInput = document.querySelector('#prompt');
      promptInput.value = 'Qt WebEngine';
      promptInput.dispatchEvent(new Event('input', { bubbles: true }));
      document.querySelector('#send').click();
    )JS");
    QTRY_COMPARE(run("document.querySelector('.assistant.streaming .message-content')?.textContent.trim()").toString(),
                 qt_test::kPartialReply);
    QCOMPARE(service.requestsFor("POST", "/api/chat").size(), 1);
    QCOMPARE(view->url().path(), QStringLiteral("/c/43"));
    QTRY_COMPARE(service.requestsFor("GET", "/vendor/markdown.js").size(), 1);
    QTRY_VERIFY(run("document.querySelector('.assistant.streaming .message-content p') != null").toBool());
    service.sendFinalDelta();
    service.finishReply();
    const auto reply = QStringLiteral("document.querySelector('#messages[aria-busy=false] .assistant .message-content')?.textContent.trim()");
    QTRY_COMPARE(run(reply).toString(), qt_test::kPartialReply + qt_test::kFinalDelta);

    view->reload();
    QTRY_COMPARE(service.requestsFor("GET", "/api/auth/me").size(), 2);
    QTRY_COMPARE(run(reply).toString(), qt_test::kPartialReply + qt_test::kFinalDelta);
    QCOMPARE(service.requestsFor("POST", "/api/auth/login").size(), 1);
    QVERIFY(!view->settings()->testAttribute(QWebEngineSettings::JavascriptCanPaste));
    if (QGuiApplication::platformName() == "offscreen") {
      QTRY_VERIFY(run("document.querySelector('.assistant .message-content p') != null").toBool());
      clickElement(view, ".assistant [aria-label=\"复制回复\"]");
      QTRY_COMPARE(QGuiApplication::clipboard()->text(), qt_test::kPartialReply + qt_test::kFinalDelta);
    }
    run("document.querySelector('#open-account').click()");
    QTRY_VERIFY(run("document.querySelector('#menu-logout').offsetHeight > 0").toBool());
    run("document.querySelector('#menu-logout').click()");
    QTRY_COMPARE(service.requestsFor("POST", "/api/auth/logout").size(), 1);
    QTRY_VERIFY(run("document.querySelector('#auth-identifier')?.offsetHeight > 0").toBool());
    view->reload();
    QTRY_COMPARE(service.requestsFor("GET", "/api/auth/me").size(), 3);
    QTRY_VERIFY(run("document.querySelector('#landing-login')?.offsetHeight > 0").toBool());
    QVERIFY(service.requestsFor("GET", "/api/auth/me").constLast().headers.value("cookie").isEmpty());
  }
};

}  // namespace

QTEST_MAIN(ChatWebEngineTest)
#include "chat_webengine_qtest.moc"
