#pragma once

#include <QWebEnginePage>
#include <QWebEngineView>
#include <QtTest>

#include <memory>
#include <optional>

namespace qt_test {

inline QVariant evaluate(QWebEnginePage& page, const QString& script)
{
  auto result = std::make_shared<std::optional<QVariant>>();
  page.runJavaScript(script, [result](const QVariant& value) { *result = value; });
  if (!QTest::qWaitFor([&] { return result->has_value(); }, 2000)) return {};
  return **result;
}

inline void clickElement(QWebEngineView* view, const QString& selector)
{
  const auto center = evaluate(*view->page(), QStringLiteral(R"JS(
    (() => {
      const box = document.querySelector('%1').getBoundingClientRect();
      return [box.x + box.width / 2, box.y + box.height / 2];
    })()
  )JS").arg(selector)).toList();
  QCOMPARE(center.size(), 2);
  QTRY_VERIFY(view->focusProxy());
  QTest::mouseClick(view->focusProxy(), Qt::LeftButton, {}, QPoint(center[0].toInt(), center[1].toInt()));
}

}  // namespace qt_test
