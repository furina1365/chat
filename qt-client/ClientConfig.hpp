#pragma once

#include <QString>
#include <QUrl>

struct ClientConfig {
  QString path;
  QUrl server;
  QString error;

  static ClientConfig load(const QString& path = {});
};
