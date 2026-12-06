#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QUrl>
#include <QUrlQuery>

class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;

struct ApiResponse {
  QJsonObject data;
  QString error;
  int status = 0;

  bool ok() const { return error.isEmpty(); }
  bool sessionEnded() const;
};

class ChatApi : public QObject {
public:
  explicit ChatApi(QObject* parent = nullptr);

  static QUrl serverUrl(const QString& address);
  static ApiResponse readResponse(QNetworkReply* reply);

  void reset(const QUrl& server = {});
  void setSessionId(const QString& id) { sessionId_ = id; }

  QNetworkReply* get(const QString& path, const QUrlQuery& query = {});
  QNetworkReply* post(const QString& path, const QJsonObject& body, bool stream = false);

private:
  QNetworkRequest request(const QString& path, const QUrlQuery& query) const;

  QNetworkAccessManager* network_ = nullptr;
  QUrl server_;
  QString sessionId_;
};
