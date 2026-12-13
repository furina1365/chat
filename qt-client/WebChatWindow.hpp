#pragma once

#include "ClientConfig.hpp"

#include <QMainWindow>

class QLabel;
class QPushButton;
class QStackedWidget;
class QWebEngineProfile;
class QWebEngineView;

class WebChatWindow final : public QMainWindow {
  Q_OBJECT

public:
  explicit WebChatWindow(ClientConfig config, QWidget* parent = nullptr);
  ~WebChatWindow() override;

private:
  void connectToServer(ClientConfig config);
  void createBrowser();
  void showError(const QString& message);
  void refresh();

  ClientConfig config_;
  QStackedWidget* pages_;
  QWidget* errorPage_;
  QLabel* message_;
  QLabel* address_;
  QPushButton* openConfig_;
  QWebEngineProfile* profile_ = nullptr;
  QWebEngineView* view_ = nullptr;
};
