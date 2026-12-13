#include "WebChatWindow.hpp"
#include "web_view_fixture.hpp"

#include <QApplication>
#include <QClipboard>
#include <QFileDialog>
#include <QTemporaryDir>
#include <QTimer>

namespace {

using qt_test::clickElement;
using qt_test::evaluate;

class ChatLiveTest : public QObject {
  Q_OBJECT

  QTemporaryDir files_;
  QString uploadPath_;
  QString savedPath_;

  // Drive Qt's own file dialogs without depending on a desktop portal or screen coordinates.
  bool eventFilter(QObject* object, QEvent* event) override
  {
    if (event->type() == QEvent::Show) {
      if (auto* dialog = qobject_cast<QFileDialog*>(object)) {
        const auto path = dialog->acceptMode() == QFileDialog::AcceptSave ? savedPath_ : uploadPath_;
        QTimer::singleShot(0, dialog, [dialog, path] {
          dialog->selectFile(path);
          QMetaObject::invokeMethod(dialog, "accept", Qt::QueuedConnection);
        });
      }
    }
    return false;
  }

private slots:
  void chatAndTransferFile()
  {
    QVERIFY(files_.isValid());
    const auto server = ClientConfig::serverUrl(qEnvironmentVariable("CHAT_QT_TEST_ORIGIN"));
    QVERIFY(!server.isEmpty());
    const ClientConfig config{{}, server, {}};
    {
      WebChatWindow window(config);
      window.show();
      auto* view = window.findChild<QWebEngineView*>();
      QVERIFY(view);
      const auto run = [&](const QString& js) { return evaluate(*view->page(), js); };
      QTRY_VERIFY_WITH_TIMEOUT(run("document.querySelector('#landing-login')?.offsetHeight > 0").toBool(), 10000);
      clickElement(view, "#auth-theme-toggle");
      QTRY_COMPARE(run("document.documentElement.dataset.theme").toString(), QStringLiteral("dark"));
      clickElement(view, "#landing-login");
      QTRY_VERIFY(run("document.activeElement.id === 'auth-identifier'").toBool());
      auto* keyboard = view->focusProxy();
      QVERIFY(keyboard);
      QTest::keyClicks(keyboard, "qt_desktop");
      QTest::keyClick(keyboard, Qt::Key_Tab);
      QTRY_VERIFY(run("document.activeElement.id === 'auth-password'").toBool());
      QTest::keyClicks(keyboard, qEnvironmentVariable("CHAT_QT_TEST_PASSWORD"));
      QTRY_VERIFY(run("document.querySelector('#auth-submit:enabled') !== null").toBool());
      QTest::keyClick(keyboard, Qt::Key_Return);
      QTRY_VERIFY(run("document.querySelector('#model-select:enabled')?.offsetHeight > 0").toBool());
      clickElement(view, "#prompt");
      QTest::keyClicks(keyboard, "Qt live question");
      QTest::keyClick(keyboard, Qt::Key_Return);
      const auto answer = QStringLiteral(
          "document.querySelector('#messages[aria-busy=false] .assistant .message-content p')?.textContent");
      QTRY_COMPARE_WITH_TIMEOUT(run(answer).toString(), QStringLiteral("answer"), 10000);
      const auto conversation = view->url();
      QVERIFY(conversation.path().startsWith("/c/"));
      QSignalSpy loaded(view, &QWebEngineView::loadFinished);
      QTest::keyClick(keyboard, Qt::Key_F5);
      QTRY_VERIFY(!loaded.isEmpty());
      QVERIFY(loaded.constLast().at(0).toBool());
      QTRY_COMPARE(run(answer).toString(), QStringLiteral("answer"));
      QCOMPARE(view->url(), conversation);

      clickElement(view, ".assistant [aria-label=\"复制回复\"]");
      QTRY_COMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("answer"));
      clickElement(view, "#prompt");
      QTest::keyClick(view->focusProxy(), Qt::Key_V, Qt::ControlModifier);
      QTRY_COMPARE(run("document.querySelector('#prompt').value").toString(), QStringLiteral("answer"));

      const QByteArray content = "Qt library test\n";
      uploadPath_ = files_.filePath("qt-upload.txt");
      savedPath_ = files_.filePath("qt-download.txt");
      QFile source(uploadPath_);
      QVERIFY(source.open(QIODevice::WriteOnly));
      QCOMPARE(source.write(content), content.size());
      source.close();
      clickElement(view, "#open-library");
      QTRY_VERIFY(run("document.querySelector('#library-file-limit')?.offsetHeight > 0").toBool());
      qApp->installEventFilter(this);
      clickElement(view, "#library-choose-files");
      QTRY_COMPARE_WITH_TIMEOUT(run("document.querySelector('#library-item-list strong')?.textContent").toString(),
                                QStringLiteral("qt-upload.txt"), 10000);
      clickElement(view, "#library-item-list .library-item-actions button");
      QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(savedPath_).size(), content.size(), 10000);
      qApp->removeEventFilter(this);
      QFile saved(savedPath_);
      QVERIFY(saved.open(QIODevice::ReadOnly));
      QCOMPARE(saved.readAll(), content);
    }

    WebChatWindow reopened(config);
    reopened.show();
    auto* view = reopened.findChild<QWebEngineView*>();
    QVERIFY(view);
    QTRY_VERIFY_WITH_TIMEOUT(evaluate(*view->page(), "document.querySelector('#landing-login')?.offsetHeight > 0").toBool(), 10000);
    QCOMPARE(evaluate(*view->page(), "document.documentElement.dataset.theme").toString(), QStringLiteral("dark"));
  }
};

}  // namespace

int main(int argc, char** argv)
{
  QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
  QApplication application(argc, argv);
  ChatLiveTest test;
  return QTest::qExec(&test, argc, argv);
}

#include "chat_live_qtest.moc"
