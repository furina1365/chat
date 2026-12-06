#include "ChatApi.hpp"

#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>

bool ApiResponse::sessionEnded() const
{
  return status == 401 || data.value("code").toString() == QStringLiteral("session_changed");
}

ChatApi::ChatApi(QObject* parent) : QObject(parent) {}

QUrl ChatApi::serverUrl(const QString& address)
{
  QUrl url(address.trimmed(), QUrl::StrictMode);
  if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https") ||
      url.host().isEmpty() || url.authority().contains('@') || url.hasQuery() ||
      url.hasFragment() || (!url.path().isEmpty() && url.path() != "/")) {
    return {};
  }
  url.setPath({});
  return url;
}

ApiResponse ChatApi::readResponse(QNetworkReply* reply)
{
  ApiResponse result;
  result.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
  const QJsonDocument document = QJsonDocument::fromJson(reply->readAll());
  result.data = document.object();
  if (result.status >= 200 && result.status < 300 && reply->error() == QNetworkReply::NoError) {
    if (!document.isObject()) result.error = tr("服务器返回了无效的 JSON。");
    return result;
  }

  result.error = result.data.value("error").toString();
  if (result.error.isEmpty()) {
    result.error = result.status && (result.status < 200 || result.status >= 300)
        ? tr("请求失败（HTTP %1）。").arg(result.status)
        : tr("连接失败。%1").arg(reply->errorString());
  }
  return result;
}

void ChatApi::reset(const QUrl& server)
{
  if (network_) network_->deleteLater();
  network_ = server.isEmpty() ? nullptr : new QNetworkAccessManager(this);
  server_ = server;
  sessionId_.clear();
}

QNetworkRequest ChatApi::request(const QString& path, const QUrlQuery& query) const
{
  QUrl url = server_;
  url.setPath(path);
  if (!query.isEmpty()) url.setQuery(query);
  QNetworkRequest request(url);
  request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
  request.setRawHeader("User-Agent", "Chat-Qt/1.0");
  request.setRawHeader("Accept", "application/json");
  request.setTransferTimeout(15000);
  if (!sessionId_.isEmpty()) request.setRawHeader("X-Chat-Session", sessionId_.toUtf8());
  return request;
}

QNetworkReply* ChatApi::get(const QString& path, const QUrlQuery& query)
{
  return network_->get(request(path, query));
}

QNetworkReply* ChatApi::post(const QString& path, const QJsonObject& body, bool stream)
{
  auto req = request(path, {});
  req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
  req.setRawHeader("X-Chat-Request", "1");
  if (stream) {
    req.setRawHeader("Accept", "text/event-stream");
    req.setTransferTimeout(0);
  }
  return network_->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
}
