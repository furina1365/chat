#include "ClientConfig.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QStandardPaths>

QUrl ClientConfig::serverUrl(const QString& address)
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

ClientConfig ClientConfig::load(const QString& path)
{
  ClientConfig config;
  if (path.isEmpty()) {
    const auto directory = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    if (directory.isEmpty()) {
      config.error = QObject::tr("系统没有可用的用户配置目录。");
      return config;
    }
    config.path = QDir(directory).filePath("chat-qt/config.json");
  } else {
    config.path = QFileInfo(path).absoluteFilePath();
  }

  QFile file(config.path);
  if (path.isEmpty() && !file.exists()) {
    const QByteArray defaults = "{\n  \"server_url\": \"http://127.0.0.1:53411\"\n}\n";
    QDir().mkpath(QFileInfo(file).absolutePath());
    if (file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
      const bool written = file.write(defaults) == defaults.size() && file.flush();
      file.close();
      if (!written) {
        config.error = QObject::tr("无法写入配置文件。请检查目录权限和磁盘空间。");
        return config;
      }
    }
  }
  if (!file.open(QIODevice::ReadOnly | QIODevice::ExistingOnly)) {
    config.error = QObject::tr("无法读取配置文件。%1").arg(file.errorString());
    return config;
  }

  const auto document = QJsonDocument::fromJson(file.readAll());
  if (!document.isObject()) {
    config.error = QObject::tr("配置文件必须包含一个有效的 JSON 对象。");
    return config;
  }
  config.server = serverUrl(document.object().value("server_url").toString());
  if (config.server.isEmpty()) {
    config.error = QObject::tr("请将配置中的 server_url 设为服务器的 HTTP 或 HTTPS 地址。");
  }
  return config;
}
