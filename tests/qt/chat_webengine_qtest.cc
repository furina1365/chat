#include "ChatRenderer.hpp"

#include <QColor>
#include <QImage>
#include <QJsonArray>
#include <QTcpServer>
#include <QTcpSocket>
#include <QWebEnginePage>
#include <QWebEngineView>
#include <QtTest>

namespace {

class ChatWebEngineTest : public QObject {
  Q_OBJECT

private slots:
  void rasterizesMathAndHighlightsCode()
  {
    ChatRenderer renderer(nullptr);
    const auto text = QStringLiteral("公式 $x^2$。\n\n```javascript\nconst result = 2;\n```");
    const QColor color("#242424");
    QTRY_VERIFY_WITH_TIMEOUT(renderer.render(text, color, 18) != nullptr, 12'000);
    const auto parts = renderer.render(text, color, 18)->value("parts").toArray();
    QCOMPARE(parts.size(), 2);
    const auto math = parts[0].toObject();
    QCOMPARE(math.value("kind").toString(), QStringLiteral("math"));
    const auto image = QImage::fromData(QByteArray::fromBase64(math.value("png").toString().toLatin1()), "PNG");
    QVERIFY(!image.isNull());
    QVERIFY(image.width() > 1 && image.height() > 1);

    const auto code = parts[1].toObject();
    QCOMPARE(code.value("kind").toString(), QStringLiteral("code"));
    QCOMPARE(code.value("language").toString(), QStringLiteral("javascript"));
    QVERIFY(code.value("source").toString().contains(QStringLiteral("const result = 2;")));
    QVERIFY(code.value("runs").toArray().contains(QJsonArray{"const", "keyword"}));
  }

  void rasterizesSvgAndPreparesAnHtmlPreview()
  {
    ChatRenderer renderer(nullptr);
    const auto text = QStringLiteral(
        "```svg\n<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"80\" height=\"40\">"
        "<rect x=\"1\" y=\"1\" width=\"78\" height=\"38\" fill=\"blue\"/></svg>\n```\n\n"
        "```html\n<!doctype html><html><body><h1>本地预览</h1></body></html>\n```");
    const QColor color("#242424");
    QTRY_VERIFY_WITH_TIMEOUT(renderer.render(text, color, 18) != nullptr, 12'000);
    const auto parts = renderer.render(text, color, 18)->value("parts").toArray();
    QCOMPARE(parts.size(), 2);
    const auto svg = parts[0].toObject();
    QCOMPARE(svg.value("kind").toString(), QStringLiteral("svg"));
    const auto image = QImage::fromData(QByteArray::fromBase64(svg.value("png").toString().toLatin1()), "PNG");
    QVERIFY(!image.isNull());
    const QSize logicalSize(svg.value("width").toInt(), svg.value("height").toInt());
    QCOMPARE(logicalSize, QSize(80, 40));
    QVERIFY(image.width() >= logicalSize.width());
    QCOMPARE(image.width() * logicalSize.height(), image.height() * logicalSize.width());
    QCOMPARE(image.pixelColor(image.width() / 2, image.height() / 2), QColor(Qt::blue));
    const auto html = parts[1].toObject();
    QCOMPARE(html.value("kind").toString(), QStringLiteral("html"));
    QVERIFY(html.value("html").toString().contains(QStringLiteral("<h1>本地预览</h1>")));
  }

  void runsPreviewScriptsWithoutParentOrNetworkAccess()
  {
    QTcpServer networkProbe;
    QVERIFY(networkProbe.listen(QHostAddress::LocalHost));
    QSignalSpy connections(&networkProbe, &QTcpServer::newConnection);
    connect(&networkProbe, &QTcpServer::newConnection, &networkProbe, [&networkProbe] {
      auto* socket = networkProbe.nextPendingConnection();
      socket->write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nAccess-Control-Allow-Origin: *\r\n"
                    "Connection: close\r\n\r\nOK");
      socket->disconnectFromHost();
    });

    ChatRenderer renderer(nullptr);
    QWidget parent;
    const auto document = QStringLiteral(R"HTML(
<!doctype html><p id="result">initial</p>
<script>
  const result = document.getElementById('result');
  result.textContent = 'rendered';
  let canReadParent = false;
  try { canReadParent = Boolean(parent.document.body); } catch (_) {}
  fetch('http://127.0.0.1:%1/preview-probe').then(
    () => report(true), () => report(false),
  );
  function report(canFetch) {
    const value = [result.textContent, canReadParent, canFetch].join(':');
    setInterval(() => parent.postMessage({ fixturePreview: value }, '*'), 25);
  }
</script>
)HTML").arg(networkProbe.serverPort());
    auto* view = renderer.previewHtml(document, &parent);
    connect(view->page(), &QWebEnginePage::loadFinished, view, [view](bool ok) {
      if (ok) view->page()->runJavaScript(QStringLiteral(R"JS(
        addEventListener('message', (event) => {
          if (event.data?.fixturePreview) document.title = event.data.fixturePreview;
        });
      )JS"));
    });
    QTRY_COMPARE_WITH_TIMEOUT(view->title(), QStringLiteral("rendered:false:false"), 12'000);
    QCOMPARE(connections.count(), 0);
  }
};

}  // namespace

QTEST_MAIN(ChatWebEngineTest)
#include "chat_webengine_qtest.moc"
