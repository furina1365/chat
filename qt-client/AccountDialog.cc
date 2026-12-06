#include "AccountDialog.hpp"

#include <QDateTime>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QNetworkReply>
#include <QSet>
#include <QVBoxLayout>

#include <utility>

namespace {

QLineEdit* addField(QFormLayout* form, const QString& label, const char* id, bool password = false)
{
  auto* field = new QLineEdit;
  field->setObjectName(id);
  field->setMinimumHeight(34);
  if (password) field->setEchoMode(QLineEdit::Password);
  form->addRow(label, field);
  return field;
}

QPushButton* primary(const QString& text, const char* id)
{
  auto* button = new QPushButton(text);
  button->setObjectName(id);
  button->setProperty("variant", "primary");
  return button;
}

QString deviceName(const QString& agent)
{
  if (agent.startsWith("Chat-Qt/")) return QStringLiteral("Chat Qt");
  for (const auto* browser : {"Edg", "OPR", "Firefox", "Chrome", "Safari"}) {
    if (agent.contains(QString::fromLatin1(browser) + '/')) {
      if (qstrcmp(browser, "Edg") == 0) return QStringLiteral("Edge");
      if (qstrcmp(browser, "OPR") == 0) return QStringLiteral("Opera");
      return QString::fromLatin1(browser);
    }
  }
  return AccountDialog::tr("其他设备");
}

}  // namespace

AccountDialog::AccountDialog(AccountAction page, ChatApi& api, const QJsonObject& user, QWidget* parent)
    : QDialog(parent), api_(api), user_(user)
{
  setObjectName("accountDialog");
  setAttribute(Qt::WA_DeleteOnClose);
  setWindowModality(Qt::WindowModal);
  setMinimumWidth(410);
  layout_ = new QVBoxLayout(this);
  layout_->setContentsMargins(20, 18, 20, 16);
  layout_->setSpacing(12);
  heading_ = new QLabel;
  heading_->setObjectName("accountHeading");
  layout_->addWidget(heading_);
  status_ = new QLabel;
  status_->setObjectName("accountStatus");
  status_->setTextFormat(Qt::PlainText);
  status_->setWordWrap(true);
  layout_->addWidget(status_);
  close_ = new QPushButton(tr("关闭"));
  close_->setAutoDefault(false);
  layout_->addWidget(close_, 0, Qt::AlignRight);
  connect(close_, &QPushButton::clicked, this, &AccountDialog::reject);

  switch (page) {
    case AccountAction::Username: showUsername(); break;
    case AccountAction::Password: showPassword(); break;
    case AccountAction::Email: verifyEmail(); break;
    case AccountAction::Devices: showDevices(); break;
    case AccountAction::Logout: break;
  }
}

void AccountDialog::reject()
{
  if (!busy_) QDialog::reject();
}

void AccountDialog::setPage(const QString& title, QWidget* content)
{
  if (content_) {
    layout_->removeWidget(content_);
    content_->hide();
    content_->deleteLater();
  }
  content_ = content;
  layout_->insertWidget(1, content_, 1);
  heading_->setText(title);
  setWindowTitle(title);
  status_->clear();
}

void AccountDialog::send(QNetworkReply* reply, std::function<void(const QJsonObject&)> complete)
{
  busy_ = true;
  content_->setEnabled(false);
  close_->setEnabled(false);
  status_->setText(tr("正在处理…"));
  connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
  connect(reply, &QNetworkReply::finished, this, [this, reply, complete = std::move(complete)] {
    const auto response = ChatApi::readResponse(reply);
    busy_ = false;
    content_->setEnabled(true);
    close_->setEnabled(true);
    status_->clear();
    if (response.ok()) {
      complete(response.data);
      return;
    }
    const auto code = response.data.value("code").toString();
    if (response.sessionEnded() && code != "invalid_credentials") {
      signOut(tr("登录会话已失效，请重新登录。"));
      return;
    }
    if (code == "reauthentication_required") verifyEmail();
    status_->setText(response.error);
  });
}

void AccountDialog::signOut(const QString& message)
{
  emit sessionClosed(message);
}

void AccountDialog::saveUser(const QJsonObject& data, const QString& message)
{
  user_ = data.value("user").toObject();
  emit userChanged(user_);
  status_->setText(message);
}

void AccountDialog::showUsername()
{
  auto* content = new QWidget;
  auto* form = new QFormLayout(content);
  auto* name = addField(form, tr("用户名"), "newUsername");
  name->setText(user_.value("username").toString());
  auto* save = primary(tr("保存"), "saveUsername");
  form->addRow(save);
  connect(name, &QLineEdit::returnPressed, save, &QPushButton::click);
  connect(save, &QPushButton::clicked, this, [this, name] {
    const auto username = name->text().trimmed();
    if (username.isEmpty()) { status_->setText(tr("请输入用户名。")); return; }
    send(api_.post("/api/auth/username", {{"username", username}}), [this, name](const auto& data) {
      saveUser(data, tr("用户名已更新。"));
      name->setText(user_.value("username").toString());
    });
  });
  setPage(tr("修改用户名"), content);
}

void AccountDialog::showPassword()
{
  auto* content = new QWidget;
  auto* form = new QFormLayout(content);
  auto* current = addField(form, tr("当前密码"), "oldPassword", true);
  auto* next = addField(form, tr("新密码"), "newPassword", true);
  auto* confirm = addField(form, tr("确认新密码"), "confirmPassword", true);
  auto* save = primary(tr("更新密码"), "savePassword");
  form->addRow(save);
  connect(confirm, &QLineEdit::returnPressed, save, &QPushButton::click);
  connect(save, &QPushButton::clicked, this, [this, current, next, confirm] {
    if (current->text().isEmpty() || next->text().isEmpty()) {
      status_->setText(tr("请输入当前密码和新密码。"));
      return;
    }
    if (next->text() != confirm->text()) {
      status_->setText(tr("两次输入的密码不一致。"));
      return;
    }
    const QJsonObject values{{"old_password", current->text()}, {"new_password", next->text()}};
    current->clear();
    next->clear();
    confirm->clear();
    send(api_.post("/api/auth/password", values), [this](const auto&) {
      signOut(tr("密码已更新，请重新登录。"));
    });
  });
  setPage(tr("修改密码"), content);
}

void AccountDialog::verifyEmail()
{
  auto* content = new QWidget;
  auto* form = new QFormLayout(content);
  auto* password = addField(form, tr("当前密码"), "verifyEmailPassword", true);
  auto* verify = primary(tr("验证密码"), "verifyEmail");
  form->addRow(verify);
  connect(password, &QLineEdit::returnPressed, verify, &QPushButton::click);
  connect(verify, &QPushButton::clicked, this, [this, password] {
    if (password->text().isEmpty()) { status_->setText(tr("请输入当前密码。")); return; }
    const QJsonObject credentials{{"password", password->text()}};
    password->clear();
    send(api_.post("/api/auth/password/verify", credentials), [this](const auto&) { showEmail(); });
  });
  setPage(tr("邮箱"), content);
}

void AccountDialog::showEmail()
{
  auto* content = new QWidget;
  auto* form = new QFormLayout(content);
  const auto current = user_.value("email").toString();
  auto* bound = new QLabel(current.isEmpty() ? tr("未绑定") : current);
  bound->setTextFormat(Qt::PlainText);
  bound->setTextInteractionFlags(Qt::TextSelectableByMouse);
  form->addRow(tr("当前邮箱"), bound);
  auto* email = addField(form, tr("新邮箱"), "newEmail");
  auto* code = addField(form, tr("验证码"), "emailCode");
  code->setMaxLength(6);
  auto* actions = new QHBoxLayout;
  auto* issue = new QPushButton(tr("发送验证码"));
  issue->setObjectName("sendEmailCode");
  auto* bind = primary(tr("绑定邮箱"), "bindEmail");
  actions->addWidget(issue);
  actions->addWidget(bind);
  form->addRow(actions);
  connect(issue, &QPushButton::clicked, this, [this, email] {
    if (email->text().trimmed().isEmpty()) { status_->setText(tr("请输入邮箱。")); return; }
    send(api_.post("/api/auth/email/code", {{"email", email->text().trimmed()}}), [this](const auto&) {
      status_->setText(tr("验证码已发送，请查收邮件。"));
    });
  });
  connect(code, &QLineEdit::returnPressed, bind, &QPushButton::click);
  connect(bind, &QPushButton::clicked, this, [this, email, code] {
    if (email->text().trimmed().isEmpty() || code->text().size() != 6) {
      status_->setText(tr("请输入邮箱和六位验证码。"));
      return;
    }
    send(api_.post("/api/auth/email/bind", {{"email", email->text().trimmed()}, {"code", code->text()}}),
         [this](const auto& data) {
           saveUser(data, {});
           showEmail();
           status_->setText(tr("邮箱已验证并绑定。"));
         });
  });
  if (!current.isEmpty()) {
    auto* unbind = new QPushButton(tr("解绑邮箱"));
    unbind->setObjectName("unbindEmail");
    form->addRow(unbind);
    connect(unbind, &QPushButton::clicked, this, [this] {
      if (QMessageBox::question(this, tr("解绑邮箱"), tr("要解绑当前邮箱吗？")) != QMessageBox::Yes) return;
      send(api_.post("/api/auth/email/unbind", {}), [this](const auto& data) {
        saveUser(data, {});
        showEmail();
        status_->setText(tr("邮箱已解绑。"));
      });
    });
  }
  setPage(tr("邮箱"), content);
}

void AccountDialog::showDevices()
{
  auto* content = new QWidget;
  auto* layout = new QVBoxLayout(content);
  devices_ = new QListWidget;
  devices_->setObjectName("devicesList");
  devices_->setMinimumHeight(160);
  layout->addWidget(devices_);
  auto* actions = new QHBoxLayout;
  more_ = new QPushButton(tr("加载更多"));
  more_->setVisible(false);
  auto* revoke = new QPushButton(tr("退出所选设备"));
  revoke->setObjectName("revokeDevice");
  revoke->setEnabled(false);
  auto* all = new QPushButton(tr("退出全部设备"));
  all->setObjectName("logoutAllDevices");
  actions->addWidget(more_);
  actions->addStretch();
  actions->addWidget(revoke);
  actions->addWidget(all);
  layout->addLayout(actions);
  connect(devices_, &QListWidget::currentItemChanged, this, [revoke](QListWidgetItem* item) { revoke->setEnabled(item); });
  connect(more_, &QPushButton::clicked, this, [this] { loadDevices(true); });
  connect(revoke, &QPushButton::clicked, this, [this] {
    const auto* item = devices_->currentItem();
    if (!item) return;
    const auto id = item->data(Qt::UserRole).toString();
    const bool current = item->data(Qt::UserRole + 1).toBool();
    if (QMessageBox::question(this, tr("退出设备"), tr("要退出所选设备吗？")) != QMessageBox::Yes) return;
    send(api_.post("/api/auth/sessions/revoke", {{"session_id", id}}), [this, current](const auto&) {
      if (current) signOut(tr("已退出当前设备。"));
      else loadDevices(false);
    });
  });
  connect(all, &QPushButton::clicked, this, [this] {
    if (QMessageBox::question(this, tr("退出全部设备"), tr("所有设备都会退出，需要重新登录。")) != QMessageBox::Yes) return;
    send(api_.post("/api/auth/logout/all", {}), [this](const auto&) {
      signOut(tr("已退出全部设备，请重新登录。"));
    });
  });
  setPage(tr("已登录设备"), content);
  loadDevices(false);
}

void AccountDialog::loadDevices(bool more)
{
  QUrlQuery query;
  if (more) query.addQueryItem("cursor", cursor_);
  send(api_.get("/api/auth/sessions", query), [this, more](const auto& data) {
    if (!more) devices_->clear();
    QSet<QString> ids;
    for (int i = 0; i < devices_->count(); ++i) ids.insert(devices_->item(i)->data(Qt::UserRole).toString());
    for (const auto& value : data.value("items").toArray()) {
      const auto device = value.toObject();
      const auto id = device.value("id").toString();
      if (id.isEmpty() || ids.contains(id)) continue;
      ids.insert(id);
      const auto agent = device.value("user_agent").toString();
      const bool current = device.value("current").toBool();
      auto label = deviceName(agent);
      if (current) label += tr("（当前设备）");
      const auto lastActive = device.value("last_active_at").toInteger();
      if (lastActive > 0) {
        label += tr("  %1").arg(QDateTime::fromMSecsSinceEpoch(lastActive).toString("MM-dd HH:mm"));
      }
      auto* item = new QListWidgetItem(label, devices_);
      item->setData(Qt::UserRole, id);
      item->setData(Qt::UserRole + 1, current);
      item->setToolTip(Qt::convertFromPlainText(agent));
    }
    cursor_ = data.value("next_cursor").toString();
    more_->setVisible(!cursor_.isEmpty() && cursor_ != "0");
    if (devices_->count() == 0) status_->setText(tr("暂无设备。"));
  });
}
