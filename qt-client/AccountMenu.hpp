#pragma once

#include <QPushButton>

class QJsonObject;
class QLabel;
class QMenu;
class QProgressBar;

enum class AccountAction { Username, Password, Email, Devices, Logout };

class AccountMenu : public QPushButton {
  Q_OBJECT

public:
  explicit AccountMenu(QWidget* parent = nullptr);

  void setUsername(const QString& username);
  void setUsage(const QJsonObject& usage);
  void setUsageUnavailable();
  void closeMenu();

signals:
  void opened();
  void actionSelected(AccountAction action);

protected:
  void paintEvent(QPaintEvent* event) override;

private:
  struct UsageRow {
    QLabel* value = nullptr;
    QProgressBar* bar = nullptr;
  };

  void openMenu();
  void updateUsage(const UsageRow& row, const QJsonObject& usage);
  void applyIcons();

  QString username_;
  QMenu* menu_ = nullptr;
  QPushButton* logout_ = nullptr;
  UsageRow personal_;
  UsageRow site_;
};
