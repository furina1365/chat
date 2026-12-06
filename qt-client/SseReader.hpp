#pragma once

#include <QByteArray>

#include <functional>

class SseReader {
public:
  using EventHandler = std::function<void(const QByteArray& event, const QByteArray& data)>;

  void feed(const QByteArray& bytes, const EventHandler& onEvent);

private:
  QByteArray pending_;
  qsizetype scanned_ = 0;
  QByteArray event_;
  QByteArray data_;
};
