#include "AccountMenu.hpp"

#include "ChatTheme.hpp"

#include <QDateTime>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QPainter>
#include <QProgressBar>
#include <QVBoxLayout>
#include <QWidgetAction>

namespace {

QIcon accountIcon(AccountAction action, const QColor& color)
{
  QPixmap pixels(32, 32);
  pixels.setDevicePixelRatio(2);
  pixels.fill(Qt::transparent);
  QPainter painter(&pixels);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setPen(QPen(color, 1.15, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  switch (action) {
    case AccountAction::Username:
      painter.drawEllipse(QPointF(8, 5), 2.5, 2.5);
      painter.drawArc(QRectF(2.5, 8, 11, 10), 0, 180 * 16);
      break;
    case AccountAction::Password:
      painter.drawRoundedRect(QRectF(3.5, 7, 9, 7), 1.5, 1.5);
      painter.drawArc(QRectF(5.5, 2, 5, 7), 0, 180 * 16);
      painter.drawLine(QPointF(8, 10), QPointF(8, 11.5));
      break;
    case AccountAction::Email:
      painter.drawRoundedRect(QRectF(2, 3.5, 12, 9), 1.5, 1.5);
      painter.drawPolyline(QPolygonF{{2.5, 5}, {8, 9}, {13.5, 5}});
      break;
    case AccountAction::Devices:
      painter.drawRoundedRect(QRectF(1.5, 2.5, 10, 8), 1, 1);
      painter.drawLine(QPointF(3, 13), QPointF(7.5, 13));
      painter.drawRoundedRect(QRectF(10, 7, 4.5, 7.5), 1, 1);
      break;
    case AccountAction::Logout:
      painter.drawPolyline(QPolygonF{{6, 2.5}, {2, 2.5}, {2, 13.5}, {6, 13.5}});
      painter.drawLine(QPointF(6.5, 8), QPointF(14, 8));
      painter.drawPolyline(QPolygonF{{11, 5}, {14, 8}, {11, 11}});
      break;
  }
  painter.end();
  return QIcon(pixels);
}

}  // namespace

AccountMenu::AccountMenu(QWidget* parent) : QPushButton(parent)
{
  setObjectName("accountEntry");
  setFixedHeight(40);
  setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  setAccessibleName(tr("账号菜单"));
  menu_ = new QMenu(this);
  menu_->setObjectName("accountMenu");
  menu_->setAccessibleName(tr("账号菜单"));
  menu_->setNoReplayFor(this);

  auto* usage = new QWidget;
  auto* layout = new QVBoxLayout(usage);
  layout->setContentsMargins(10, 8, 10, 5);
  layout->setSpacing(6);
  auto* heading = new QLabel(tr("24 小时 Token 用量"));
  heading->setObjectName("usageCaption");
  layout->addWidget(heading);
  const auto addUsage = [layout](const QString& title, const char* name) {
    auto* row = new QHBoxLayout;
    auto* caption = new QLabel(title);
    caption->setObjectName("usageCaption");
    row->addWidget(caption);
    auto* value = new QLabel(tr("正在读取…"));
    value->setObjectName(name);
    value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    row->addWidget(value, 1);
    layout->addLayout(row);
    auto* bar = new QProgressBar;
    bar->setObjectName("usageBar");
    bar->setRange(0, 1000);
    bar->setValue(0);
    bar->setTextVisible(false);
    bar->setFixedHeight(3);
    layout->addWidget(bar);
    return UsageRow{value, bar};
  };
  personal_ = addUsage(tr("个人"), "personalTokenUsage");
  site_ = addUsage(tr("全站"), "siteTokenUsage");
  auto* usageAction = new QWidgetAction(menu_);
  usageAction->setDefaultWidget(usage);
  menu_->addAction(usageAction);
  menu_->addSeparator();

  const auto addItem = [this](AccountAction action, const QString& label, const char* id) {
    auto* item = menu_->addAction(label);
    item->setObjectName(id);
    item->setData(static_cast<int>(action));
    connect(item, &QAction::triggered, this, [this, action] { emit actionSelected(action); });
  };
  addItem(AccountAction::Username, tr("修改用户名"), "changeUsername");
  addItem(AccountAction::Password, tr("修改密码"), "changePassword");
  addItem(AccountAction::Email, tr("邮箱"), "manageEmail");
  addItem(AccountAction::Devices, tr("已登录设备"), "manageDevices");
  menu_->addSeparator();
  logout_ = new QPushButton(tr("退出登录"));
  logout_->setObjectName("logoutButton");
  auto* logoutAction = new QWidgetAction(menu_);
  logoutAction->setDefaultWidget(logout_);
  menu_->addAction(logoutAction);
  connect(logout_, &QPushButton::clicked, this, [this] {
    menu_->close();
    emit actionSelected(AccountAction::Logout);
  });
  connect(this, &QPushButton::clicked, this, &AccountMenu::openMenu);
  connect(menu_, &QMenu::aboutToShow, this, &AccountMenu::opened);
  connect(menu_, &QMenu::aboutToHide, this, qOverload<>(&AccountMenu::update));
}

void AccountMenu::setUsername(const QString& username)
{
  username_ = username;
  setAccessibleName(username.isEmpty() ? tr("账号菜单") : tr("%1，账号菜单").arg(username));
  for (const auto& row : {personal_, site_}) {
    row.value->setText(tr("正在读取…"));
    row.value->setToolTip({});
    row.bar->setValue(0);
  }
  update();
}

void AccountMenu::setUsage(const QJsonObject& usage)
{
  updateUsage(personal_, usage.value("personal").toObject());
  updateUsage(site_, usage.value("site").toObject());
}

void AccountMenu::setUsageUnavailable()
{
  for (const auto& row : {personal_, site_}) {
    row.value->setText(tr("暂不可用"));
    row.value->setToolTip({});
    row.bar->setValue(0);
  }
}

void AccountMenu::updateUsage(const UsageRow& row, const QJsonObject& usage)
{
  const auto tokens = usage.value("confirmed_tokens").toInteger();
  const auto limit = usage.value("limit").toInteger();
  const QLocale locale;
  row.value->setText(tr("%1 / %2").arg(locale.toString(tokens), locale.toString(limit)));
  row.bar->setValue(limit > 0 ? qRound(qBound(0.0, double(tokens) / limit, 1.0) * 1000) : 0);
  QString details;
  if (usage.value("missing_usage").toBool()) details = tr("有些调用尚未报告完整用量。");
  const auto recoverAt = usage.value("recover_at").toInteger();
  if (recoverAt > 0) {
    if (!details.isEmpty()) details += '\n';
    details += tr("预计 %1 恢复额度。").arg(QDateTime::fromMSecsSinceEpoch(recoverAt).toString("MM-dd HH:mm"));
  }
  row.value->setToolTip(details);
}

void AccountMenu::applyIcons()
{
  const auto& theme = chatTheme(window()->property("darkTheme").toBool());
  for (auto* item : menu_->actions()) {
    if (!item->data().isValid()) continue;
    const auto action = static_cast<AccountAction>(item->data().toInt());
    item->setIcon(accountIcon(action, QColor(theme.secondary)));
  }
  logout_->setIcon(accountIcon(AccountAction::Logout, QColor(theme.error)));
}

void AccountMenu::openMenu()
{
  if (username_.isEmpty() || !isEnabled()) return;
  applyIcons();
  menu_->setFixedWidth(width());
  const auto height = menu_->sizeHint().height();
  const QPoint location = mapToGlobal(QPoint(0, -height - 6));
  menu_->popup(location);
  update();
}

void AccountMenu::closeMenu()
{
  menu_->close();
}

void AccountMenu::paintEvent(QPaintEvent* event)
{
  QPushButton::paintEvent(event);
  const auto& theme = chatTheme(window()->property("darkTheme").toBool());
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  if (menu_->isVisible()) {
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(theme.active));
    painter.drawRoundedRect(rect().adjusted(1, 1, -1, -1), 7, 7);
  }
  const QRect avatar(8, (height() - 24) / 2, 24, 24);
  painter.setPen(Qt::NoPen);
  painter.setBrush(QColor(theme.accent));
  painter.drawEllipse(avatar);
  painter.setPen(QColor(theme.accentText));
  painter.drawText(avatar, Qt::AlignCenter, username_.left(1).toUpper());
  painter.setPen(QColor(isEnabled() ? theme.text : theme.disabled));
  painter.drawText(QRect(40, 0, qMax(0, width() - 65), height()), Qt::AlignVCenter,
                   fontMetrics().elidedText(username_, Qt::ElideRight, qMax(0, width() - 65)));
  painter.setPen(QPen(QColor(theme.secondary), 1.1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  const QPointF center(width() - 15, height() / 2.0);
  const qreal direction = menu_->isVisible() ? -1 : 1;
  painter.drawPolyline(QPolygonF{center + QPointF(-3.5, -1.5 * direction), center + QPointF(0, 2 * direction),
                                 center + QPointF(3.5, -1.5 * direction)});
}
