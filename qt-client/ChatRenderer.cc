#include "ChatRenderer.hpp"

#include <QColor>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRegularExpression>
#include <QUuid>
#include <QWebEnginePage>
#include <QWebEngineDownloadRequest>
#include <QWebEngineProfile>
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
#include <QWebEnginePermission>
#endif
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineSettings>
#include <QWebEngineUrlRequestInfo>
#include <QWebEngineUrlRequestInterceptor>
#include <QWebEngineView>

#include <utility>

namespace {

const QUrl kRasterPage("qrc:/chat-render/raster.html");

QString json(const QJsonValue& value)
{
  return QString::fromUtf8(QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact));
}

QString mathStyle()
{
  QFile style(":/chat-render/vendor/katex.css");
  if (!style.open(QIODevice::ReadOnly)) return {};
  QString css = QString::fromUtf8(style.readAll());
  static const QRegularExpression font(R"(url\(fonts/([\w.-]+\.woff2)\))");
  auto matches = font.globalMatch(css);
  while (matches.hasNext()) {
    const auto match = matches.next();
    QFile file(":/chat-render/vendor/fonts/" + match.captured(1));
    if (file.open(QIODevice::ReadOnly)) {
      css.replace(match.captured(), "url(data:font/woff2;base64," + QString::fromLatin1(file.readAll().toBase64()) + ")");
    }
  }
  return css;
}

class OfflineRequests final : public QWebEngineUrlRequestInterceptor {
public:
  OfflineRequests(bool raster, QObject* parent) : QWebEngineUrlRequestInterceptor(parent), raster_(raster) {}

  void interceptRequest(QWebEngineUrlRequestInfo& request) override
  {
    const auto url = request.requestUrl();
    const auto scheme = url.scheme();
    if (scheme == "data" || url == QUrl("about:blank") || url == QUrl("about:srcdoc")) return;
    if (raster_ && scheme == "qrc" && url.path().startsWith("/chat-render/")) return;
    if (!raster_ && scheme == "blob" && request.resourceType() != QWebEngineUrlRequestInfo::ResourceTypeMainFrame &&
        request.resourceType() != QWebEngineUrlRequestInfo::ResourceTypeSubFrame) return;
    request.block(true);
  }

private:
  const bool raster_;
};

class OfflinePage final : public QWebEnginePage {
public:
  OfflinePage(QWebEngineProfile* profile, bool raster, QObject* parent)
      : QWebEnginePage(profile, parent), raster_(raster)
  {
    auto* options = settings();
    options->setAttribute(QWebEngineSettings::JavascriptCanOpenWindows, false);
    options->setAttribute(QWebEngineSettings::JavascriptCanAccessClipboard, false);
    options->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls, false);
    options->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, false);
    options->setAttribute(QWebEngineSettings::LocalStorageEnabled, false);
    options->setAttribute(QWebEngineSettings::PluginsEnabled, false);
    options->setAttribute(QWebEngineSettings::DnsPrefetchEnabled, false);
    options->setAttribute(QWebEngineSettings::HyperlinkAuditingEnabled, false);
    options->setAttribute(QWebEngineSettings::PlaybackRequiresUserGesture, true);
    if (!raster) {
      QWebEngineScript isolate;
      isolate.setName("Offline preview");
      isolate.setWorldId(QWebEngineScript::MainWorld);
      isolate.setInjectionPoint(QWebEngineScript::DocumentCreation);
      isolate.setRunsOnSubFrames(true);
      isolate.setSourceCode(QStringLiteral(R"JS(
        for (const name of ['RTCPeerConnection', 'webkitRTCPeerConnection']) {
          Object.defineProperty(window, name, { value: undefined, writable: false, configurable: false });
        }
      )JS"));
      scripts().insert(isolate);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
      connect(this, &QWebEnginePage::permissionRequested, this, [](QWebEnginePermission permission) { permission.deny(); });
#else
      connect(this, &QWebEnginePage::featurePermissionRequested, this, [this](const QUrl& origin, Feature feature) {
        setFeaturePermission(origin, feature, PermissionDeniedByUser);
      });
#endif
    }
  }

protected:
  bool acceptNavigationRequest(const QUrl& url, NavigationType, bool mainFrame) override
  {
    if (raster_) return mainFrame && url == kRasterPage;
    if (mainFrame && url.scheme() == "data" && !shellLoaded_) {
      shellLoaded_ = true;
      return true;
    }
    return !mainFrame && (url == QUrl("about:srcdoc") || url == QUrl("about:blank"));
  }

  QWebEnginePage* createWindow(WebWindowType) override { return nullptr; }
  void javaScriptAlert(const QUrl&, const QString&) override {}
  bool javaScriptConfirm(const QUrl&, const QString&) override { return false; }
  bool javaScriptPrompt(const QUrl&, const QString&, const QString&, QString*) override { return false; }

private:
  const bool raster_;
  bool shellLoaded_ = false;
};

QWebEngineProfile* offlineProfile(bool raster, QObject* owner)
{
  auto* profile = new QWebEngineProfile(owner);
  profile->setUrlRequestInterceptor(new OfflineRequests(raster, profile));
  QObject::connect(profile, &QWebEngineProfile::downloadRequested, profile, [](QWebEngineDownloadRequest* download) {
    download->cancel();
  });
  return profile;
}

}  // namespace

ChatRenderer::ChatRenderer(QObject* parent) : QObject(parent) {}

ChatRenderer::~ChatRenderer()
{
  running_.reset();
  delete renderer_;
}

const QJsonObject* ChatRenderer::render(const QString& source, const QColor& color, int pixels)
{
  const auto hash = QCryptographicHash::hash(source.toUtf8(), QCryptographicHash::Sha256).toHex();
  const auto key = QString::fromLatin1(hash) + color.name() + QString::number(pixels);
  if (const auto* result = results_.object(key)) return result;
  if (renderedLive_ && renderedLive_->source == source && liveColor_ == color.name() && livePixels_ == pixels) {
    return &renderedLive_->data;
  }
  if (!unavailable_ && !waiting_.contains(key)) {
    const auto token = "CHATWIDGET" + QUuid::createUuid().toString(QUuid::Id128) + "X";
    waiting_.insert(key);
    queue_.enqueue({key, source, color.name(), pixels, token});
    if (!renderer_) startRenderer();
    else next();
  }
  return nullptr;
}

void ChatRenderer::requestLive(const QString& message, const QString& source, const QColor& color, int pixels)
{
  if (message != liveMessage_ || color.name() != liveColor_ || pixels != livePixels_) {
    ++liveEpoch_;
    liveMessage_ = message;
    liveColor_ = color.name();
    livePixels_ = pixels;
    renderedLive_.reset();
    queuedLive_.reset();
  }
  if (unavailable_ || (renderedLive_ && renderedLive_->source == source) ||
      (running_ && running_->liveEpoch == liveEpoch_ && running_->source == source) ||
      (queuedLive_ && queuedLive_->source == source)) return;
  const auto token = "CHATWIDGET" + QUuid::createUuid().toString(QUuid::Id128) + "X";
  queuedLive_ = Request{{}, source, liveColor_, pixels, token, liveEpoch_};
  if (!renderer_) startRenderer();
  else next();
}

const ChatRenderer::LiveResult* ChatRenderer::liveResult(const QString& message, const QColor& color, int pixels) const
{
  if (message != liveMessage_ || color.name() != liveColor_ || pixels != livePixels_) return nullptr;
  return renderedLive_ ? &*renderedLive_ : nullptr;
}

void ChatRenderer::cancelQueuedLive()
{
  queuedLive_.reset();
}

void ChatRenderer::startRenderer()
{
  rendererProfile_ = offlineProfile(true, this);
  renderer_ = new OfflinePage(rendererProfile_, true, this);
  const auto failed = [this] {
    unavailable_ = true;
    ready_ = false;
    reset();
    emit liveRendered();
  };
  connect(renderer_, &QWebEnginePage::renderProcessTerminated, this, failed);
  connect(renderer_, &QWebEnginePage::loadFinished, this, [this, failed](bool ok) {
    if (!ok) {
      failed();
      return;
    }
    renderer_->runJavaScript("configureRaster(" + json(mathStyle()) + "[0]); true", [this, failed](const QVariant& configured) {
      if (!configured.toBool()) {
        failed();
        return;
      }
      ready_ = true;
      next();
    });
  });
  connect(renderer_, &QWebEnginePage::titleChanged, this, [this](const QString& title) {
    if (!running_ || title != running_->token) return;
    const auto token = running_->token;
    const QPointer<ChatRenderer> owner(this);
    renderer_->runJavaScript("rasterResult", [owner, token](const QVariant& value) {
      if (!owner || !owner->running_ || owner->running_->token != token) return;
      owner->complete(value);
    });
  });
  renderer_->load(kRasterPage);
}

void ChatRenderer::complete(const QVariant& value)
{
  const auto& request = *running_;
  const auto result = value.toString().toUtf8();
  auto data = QJsonDocument::fromJson(result).object();
  if (request.liveEpoch == liveEpoch_) {
    renderedLive_ = LiveResult{request.source, std::move(data)};
    emit liveRendered();
  } else if (request.liveEpoch == 0 && waiting_.remove(request.key)) {
    if (!data.contains("html") || result.size() > results_.maxCost() - results_.totalCost() - 1024) data = {};
    results_.insert(request.key, new QJsonObject(data), data.isEmpty() ? 1 : result.size());
    emit rendered();
  }
  running_.reset();
  next();
}

void ChatRenderer::next()
{
  if (!ready_ || running_) return;
  if (queuedLive_) running_ = std::exchange(queuedLive_, std::nullopt);
  else if (!queue_.isEmpty()) running_ = queue_.dequeue();
  else return;
  const auto& active = *running_;
  const QJsonObject request{{"source", active.source}, {"color", active.color}, {"pixels", active.pixels}, {"prefix", active.token},
                            {"streamKey", active.liveEpoch ? QString::number(active.liveEpoch) : QString{}}};
  renderer_->runJavaScript("rasterReply(" + json(request) + "[0]);");
}

void ChatRenderer::reset()
{
  results_.clear();
  queue_.clear();
  waiting_.clear();
  ++liveEpoch_;
  queuedLive_.reset();
  renderedLive_.reset();
  liveMessage_.clear();
  if (ready_) renderer_->runJavaScript("clearLiveRasterCache()");
}

QWebEngineView* ChatRenderer::previewHtml(const QString& document, QWidget* parent)
{
  if (!previewProfile_) previewProfile_ = offlineProfile(false, this);
  auto* view = new QWebEngineView(parent);
  view->setContextMenuPolicy(Qt::NoContextMenu);
  auto* page = new OfflinePage(previewProfile_, false, view);
  view->setPage(page);
  page->setAudioMuted(true);
  connect(page, &QWebEnginePage::loadFinished, page, [page, document](bool ok) {
    if (ok) page->runJavaScript("const frame = document.getElementById('frame'); "
                               "if (frame && !frame.hasAttribute('srcdoc')) frame.srcdoc = " + json(document) + "[0];");
  });
  page->setHtml(QStringLiteral(R"HTML(
<!doctype html><meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; frame-src about:; script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src data: blob:; font-src data:; media-src data: blob:; base-uri 'none'; form-action 'none' ">
<style>html, body, iframe { display:block; width:100%; height:100%; border:0; margin:0; }</style>
<iframe id="frame" title="HTML 预览" sandbox="allow-scripts" referrerpolicy="no-referrer"></iframe>
)HTML"));
  return view;
}
