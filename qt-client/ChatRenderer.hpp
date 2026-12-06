#pragma once

#include <QCache>
#include <QJsonObject>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <optional>

class QColor;
class QWebEnginePage;
class QWebEngineProfile;
class QWebEngineView;
class QWidget;

class ChatRenderer : public QObject {
  Q_OBJECT

public:
  explicit ChatRenderer(QObject* parent);
  ~ChatRenderer() override;

  const QJsonObject* render(const QString& source, const QColor& color, int pixels);
  void requestLive(const QString& message, const QString& source, const QColor& color, int pixels);
  struct LiveResult {
    QString source;
    QJsonObject data;
  };
  const LiveResult* liveResult(const QString& message, const QColor& color, int pixels) const;
  void cancelQueuedLive();
  bool isAvailable() const { return !unavailable_; }
  QWebEngineView* previewHtml(const QString& document, QWidget* parent);
  void reset();

signals:
  void rendered();
  void liveRendered();

private:
  struct Request {
    QString key;
    QString source;
    QString color;
    int pixels = 16;
    QString token;
    quint64 liveEpoch = 0;
  };

  void startRenderer();
  void next();
  void complete(const QVariant& value);

  QWebEngineProfile* rendererProfile_ = nullptr;
  QWebEnginePage* renderer_ = nullptr;
  QWebEngineProfile* previewProfile_ = nullptr;
  QCache<QString, QJsonObject> results_{24 * 1024 * 1024};
  QQueue<Request> queue_;
  QSet<QString> waiting_;
  std::optional<Request> running_;
  std::optional<Request> queuedLive_;
  std::optional<LiveResult> renderedLive_;
  QString liveMessage_;
  QString liveColor_;
  int livePixels_ = 0;
  quint64 liveEpoch_ = 1;
  bool ready_ = false;
  bool unavailable_ = false;
};
