#include "WebChatWindow.hpp"

#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QShortcut>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <QWebEngineDownloadRequest>
#include <QWebEngineLoadingInfo>
#include <QWebEngineNavigationRequest>
#include <QWebEngineNewWindowRequest>
#include <QWebEnginePage>
#include <QWebEngineProfile>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineSettings>
#include <QWebEngineView>

#include <utility>

namespace {

bool isWebUrl(const QUrl& url)
{
  return url.isValid() && (url.scheme() == "https" || url.scheme() == "http") &&
         !url.host().isEmpty() && !url.authority().contains('@');
}

bool sameOrigin(const QUrl& server, const QUrl& url)
{
  const int port = server.scheme() == "https" ? 443 : 80;
  return isWebUrl(url) && url.scheme() == server.scheme() && url.host() == server.host() &&
         url.port(port) == server.port(port);
}

void saveDownload(QWidget* parent, QWebEngineDownloadRequest* download)
{
  const QPointer<QWebEngineDownloadRequest> request(download);
  const auto name = QFileInfo(download->suggestedFileName()).fileName();
  const auto path = QFileDialog::getSaveFileName(parent, QObject::tr("保存文件"),
      QDir(download->downloadDirectory()).filePath(name));
  if (!request) return;
  if (path.isEmpty()) {
    request->cancel();
    return;
  }
  const QFileInfo file(path);
  request->setDownloadDirectory(file.absolutePath());
  request->setDownloadFileName(file.fileName());
  QObject::connect(request, &QWebEngineDownloadRequest::stateChanged, parent,
      [parent, download](QWebEngineDownloadRequest::DownloadState state) {
        if (state == QWebEngineDownloadRequest::DownloadInterrupted)
          QMessageBox::warning(parent, QObject::tr("下载中断"), download->interruptReasonString());
      });
  request->accept();
}

}  // namespace

WebChatWindow::WebChatWindow(ClientConfig config, QWidget* parent)
    : QMainWindow(parent), pages_(new QStackedWidget), errorPage_(new QWidget),
      message_(new QLabel), address_(new QLabel), openConfig_(new QPushButton(tr("打开配置文件")))
{
  setWindowTitle(tr("Chat"));
  resize(1280, 820);
  setMinimumSize(360, 420);
  setCentralWidget(pages_);
  pages_->addWidget(errorPage_);

  auto* layout = new QVBoxLayout(errorPage_);
  layout->setContentsMargins(24, 24, 24, 24);
  layout->setSpacing(14);
  layout->addStretch();
  auto* title = new QLabel(tr("无法打开 Chat"));
  auto font = title->font();
  font.setPointSizeF(font.pointSizeF() * 1.5);
  font.setBold(true);
  title->setFont(font);
  layout->addWidget(title, 0, Qt::AlignHCenter);
  for (auto* label : {message_, address_}) {
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setAlignment(Qt::AlignCenter);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(label);
  }
  auto* actions = new QHBoxLayout;
  auto* retry = new QPushButton(tr("重新连接"));
  retry->setObjectName("retryButton");
  retry->setDefault(true);
  openConfig_->setObjectName("openConfigButton");
  actions->addStretch();
  actions->addWidget(openConfig_);
  actions->addWidget(retry);
  actions->addStretch();
  layout->addLayout(actions);
  layout->addStretch();
  connect(retry, &QPushButton::clicked, this, &WebChatWindow::refresh);
  connect(openConfig_, &QPushButton::clicked, this, [this] {
    const QFileInfo file(config_.path);
    QDesktopServices::openUrl(QUrl::fromLocalFile(file.exists() ? file.absoluteFilePath() : file.absolutePath()));
  });
  new QShortcut(QKeySequence::Refresh, this, [this] { refresh(); });
  new QShortcut(QKeySequence::Back, this, [this] {
    if (view_ && view_->isVisible()) view_->back();
  });
  new QShortcut(QKeySequence::Forward, this, [this] {
    if (view_ && view_->isVisible()) view_->forward();
  });
  connectToServer(std::move(config));
}

WebChatWindow::~WebChatWindow()
{
  // The profile must outlive its page and flush its cache before QApplication exits.
  delete view_;
  delete profile_;
}

void WebChatWindow::refresh()
{
  if (pages_->currentWidget() == errorPage_) {
    connectToServer(ClientConfig::load(config_.path));
  } else {
    view_->reload();
  }
}

void WebChatWindow::showError(const QString& message)
{
  message_->setText(message);
  address_->setText(config_.server.isEmpty() ? config_.path : config_.server.toDisplayString());
  openConfig_->setEnabled(!config_.path.isEmpty());
  pages_->setCurrentWidget(errorPage_);
}

void WebChatWindow::connectToServer(ClientConfig config)
{
  if (view_ && config.server != config_.server) {
    delete view_;
    view_ = nullptr;
    delete profile_;
    profile_ = nullptr;
  }
  config_ = std::move(config);
  if (!config_.error.isEmpty() || config_.server.isEmpty()) {
    showError(config_.error);
    return;
  }
  if (!view_) createBrowser();
  pages_->setCurrentWidget(view_);
  view_->load(config_.server);
  view_->setFocus();
}

void WebChatWindow::createBrowser()
{
  const auto key = QCryptographicHash::hash(config_.server.toEncoded(), QCryptographicHash::Sha256).toHex();
  profile_ = new QWebEngineProfile("chat-" + QString::fromLatin1(key), this);
  profile_->setPersistentCookiesPolicy(QWebEngineProfile::NoPersistentCookies);
  profile_->setHttpCacheMaximumSize(32 * 1024 * 1024);
  view_ = new QWebEngineView;
  view_->setObjectName("webView");
  pages_->addWidget(view_);
  auto* page = new QWebEnginePage(profile_, view_);
  view_->setPage(page);
  auto* settings = page->settings();
  // Allow user-initiated copy without exposing clipboard reads to page scripts.
  settings->setAttribute(QWebEngineSettings::JavascriptCanAccessClipboard, true);
  settings->setAttribute(QWebEngineSettings::JavascriptCanPaste, false);
  settings->setAttribute(QWebEngineSettings::NavigateOnDropEnabled, false);
  settings->setAttribute(QWebEngineSettings::ErrorPageEnabled, false);
  settings->setUnknownUrlSchemePolicy(QWebEngineSettings::DisallowUnknownUrlSchemes);

  // Seed the old desktop preference only until the user picks a web theme.
  if (QSettings().value("appearance/dark", false).toBool()) {
    QWebEngineScript theme;
    theme.setInjectionPoint(QWebEngineScript::DocumentCreation);
    theme.setSourceCode(QStringLiteral(
        "if (localStorage.getItem('chat:theme') === null) localStorage.setItem('chat:theme', 'dark');"));
    page->scripts().insert(theme);
  }

  connect(page, &QWebEnginePage::navigationRequested, this, [this](QWebEngineNavigationRequest& request) {
    if (!request.isMainFrame() || sameOrigin(config_.server, request.url())) return;
    request.reject();
    if (request.navigationType() == QWebEngineNavigationRequest::RedirectNavigation)
      showError(tr("服务器跳转到了其他地址，请在配置中填写最终的服务地址。"));
  });
  connect(page, &QWebEnginePage::newWindowRequested, this, [this, page](QWebEngineNewWindowRequest& request) {
    const auto url = request.requestedUrl();
    if (!request.isUserInitiated() || !isWebUrl(url)) return;
    if (!sameOrigin(config_.server, url)) {
      QDesktopServices::openUrl(url);
    } else if (url.path() == "/api/chat/attachments/content") {
      page->download(url);
    } else {
      view_->load(url);
    }
  });
  connect(profile_, &QWebEngineProfile::downloadRequested, this, [this](QWebEngineDownloadRequest* request) {
    if (request->page() != view_->page()) return;
    const auto url = request->url();
    if (sameOrigin(config_.server, url.scheme() == "blob" ? QUrl(url.path()) : url))
      saveDownload(this, request);
  });
  connect(page, &QWebEnginePage::loadingChanged, this, [this](const QWebEngineLoadingInfo& info) {
    if (info.status() != QWebEngineLoadingInfo::LoadFailedStatus) return;
    showError(tr("请检查服务地址和网络连接，确认服务器已启动。\n%1").arg(info.errorString()));
  });
  connect(page, &QWebEnginePage::renderProcessTerminated, this,
      [this](QWebEnginePage::RenderProcessTerminationStatus status, int) {
        if (status != QWebEnginePage::NormalTerminationStatus)
          showError(tr("页面进程意外退出，请重新连接。"));
      });
}
