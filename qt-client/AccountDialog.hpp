#pragma once

#include "AccountMenu.hpp"
#include "ChatApi.hpp"

#include <QDialog>

#include <functional>

class QLabel;
class QListWidget;
class QVBoxLayout;

class AccountDialog : public QDialog {
  Q_OBJECT

public:
  AccountDialog(AccountAction page, ChatApi& api, const QJsonObject& user, QWidget* parent);

signals:
  void userChanged(const QJsonObject& user);
  void sessionClosed(const QString& message);

protected:
  void reject() override;

private:
  void setPage(const QString& title, QWidget* content);
  void showUsername();
  void showPassword();
  void verifyEmail();
  void showEmail();
  void showDevices();
  void loadDevices(bool more);
  void send(QNetworkReply* reply, std::function<void(const QJsonObject&)> complete);
  void signOut(const QString& message);
  void saveUser(const QJsonObject& data, const QString& message);

  ChatApi& api_;
  QJsonObject user_;
  QVBoxLayout* layout_ = nullptr;
  QWidget* content_ = nullptr;
  QLabel* heading_ = nullptr;
  QLabel* status_ = nullptr;
  QPushButton* close_ = nullptr;
  bool busy_ = false;

  QListWidget* devices_ = nullptr;
  QPushButton* more_ = nullptr;
  QString cursor_;
};
