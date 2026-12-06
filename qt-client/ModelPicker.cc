#include "ModelPicker.hpp"

#include "ChatTheme.hpp"

#include <QFrame>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QScreen>
#include <QSignalBlocker>
#include <QSlider>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <utility>

namespace {

QString effortLabel(const QString& effort)
{
  return effort == "max" ? QStringLiteral("Max") : QStringLiteral("High");
}

}  // namespace

ModelPicker::ModelPicker(QWidget* parent) : QPushButton(parent)
{
  setObjectName("models");
  setMinimumWidth(120);
  setMaximumWidth(310);
  setFixedHeight(28);

  menu_ = new QMenu(this);
  menu_->setObjectName("modelMenu");
  menu_->setAccessibleName(tr("模型和思考强度"));
  menu_->setNoReplayFor(this);
  menu_->setToolTipsVisible(true);

  auto* effortPanel = new QFrame;
  effortPanel->setObjectName("effortPanel");
  auto* layout = new QVBoxLayout(effortPanel);
  layout->setContentsMargins(10, 8, 10, 6);
  layout->setSpacing(5);
  auto* header = new QHBoxLayout;
  auto* caption = new QLabel(tr("思考强度"));
  caption->setObjectName("effortCaption");
  header->addWidget(caption, 1);
  effortValue_ = new QLabel;
  effortValue_->setObjectName("effortValue");
  header->addWidget(effortValue_);
  layout->addLayout(header);

  effortSlider_ = new QSlider(Qt::Horizontal);
  effortSlider_->setObjectName("reasoningEffortSlider");
  effortSlider_->setAccessibleName(tr("思考强度"));
  effortSlider_->setSingleStep(1);
  effortSlider_->setPageStep(1);
  layout->addWidget(effortSlider_);

  effortScale_ = new QWidget;
  auto* scale = new QHBoxLayout(effortScale_);
  scale->setContentsMargins(0, 0, 0, 0);
  highLabel_ = new QLabel;
  highLabel_->setObjectName("effortCaption");
  maxLabel_ = new QLabel;
  maxLabel_->setObjectName("effortCaption");
  scale->addWidget(highLabel_);
  scale->addStretch();
  scale->addWidget(maxLabel_);
  layout->addWidget(effortScale_);

  effortAction_ = new QWidgetAction(menu_);
  effortAction_->setDefaultWidget(effortPanel);
  modelSection_ = menu_->addSection(tr("选择模型"));

  connect(this, &QPushButton::clicked, this, &ModelPicker::openMenu);
  connect(menu_, &QMenu::aboutToShow, this, qOverload<>(&ModelPicker::update));
  connect(menu_, &QMenu::aboutToHide, this, qOverload<>(&ModelPicker::update));
  connect(effortSlider_, &QSlider::valueChanged, this, [this](int value) {
    if (selected_ < 0 || value >= models_.at(selected_).efforts.size()) return;
    effort_ = models_.at(selected_).efforts.at(value);
    syncControls();
    emit selectionEdited();
  });
  syncControls();
}

void ModelPicker::setModels(const QJsonArray& models)
{
  menu_->close();
  for (auto* action : modelActions_) delete action;
  modelActions_.clear();
  models_.clear();

  for (const auto& value : models) {
    const auto item = value.toObject();
    Model model{item.value("provider").toString(), item.value("model").toString(), {}};
    if (model.provider.isEmpty() || model.name.isEmpty()) continue;
    for (const auto& value : item.value("reasoning_efforts").toArray()) {
      const auto effort = value.toString();
      if ((effort == "high" || effort == "max") && !model.efforts.contains(effort)) {
        model.efforts.append(effort);
      }
    }
    const int index = models_.size();
    const auto label = QStringLiteral("%1 / %2").arg(model.provider, model.name);
    models_.append(std::move(model));
    auto* option = menu_->addAction(QString(label).replace('&', "&&"));
    option->setCheckable(true);
    option->setToolTip(label);
    connect(option, &QAction::triggered, this, [this, index] {
      if (index != selected_) {
        selected_ = index;
        effort_ = models_.at(index).efforts.value(0);
        emit selectionEdited();
      }
      syncControls();
    });
    modelActions_.append(option);
  }
  setSelection({});
}

void ModelPicker::setSelection(const ModelChoice& choice)
{
  selected_ = models_.isEmpty() ? -1 : 0;
  for (qsizetype i = 0; i < models_.size(); ++i) {
    const auto& model = models_.at(i);
    if (choice.provider == model.provider && choice.model == model.name) {
      selected_ = i;
      break;
    }
  }
  const bool matched = selected_ >= 0 && models_.at(selected_).provider == choice.provider &&
                       models_.at(selected_).name == choice.model;
  const auto efforts = selected_ < 0 ? QStringList{} : models_.at(selected_).efforts;
  effort_ = matched && efforts.contains(choice.reasoningEffort) ? choice.reasoningEffort : efforts.value(0);
  syncControls();
}

ModelChoice ModelPicker::selection() const
{
  if (selected_ < 0) return {};
  const auto& model = models_.at(selected_);
  return {model.provider, model.name, effort_};
}

QString ModelPicker::modelLabel() const
{
  if (selected_ < 0) return tr("模型不可用");
  const auto& model = models_.at(selected_);
  return QStringLiteral("%1 / %2").arg(model.provider, model.name);
}

void ModelPicker::syncControls()
{
  for (qsizetype i = 0; i < modelActions_.size(); ++i) modelActions_.at(i)->setChecked(i == selected_);
  const auto efforts = selected_ < 0 ? QStringList{} : models_.at(selected_).efforts;
  const QSignalBlocker blocked(effortSlider_);
  modelSection_->setVisible(!modelActions_.isEmpty());
  if (efforts.isEmpty()) {
    menu_->removeAction(effortAction_);
  } else {
    if (!menu_->actions().contains(effortAction_)) menu_->insertAction(modelSection_, effortAction_);
    effortValue_->setText(effortLabel(effort_));
    effortSlider_->setAccessibleDescription(effortValue_->text());
    effortSlider_->setRange(0, efforts.size() - 1);
    effortSlider_->setValue(efforts.indexOf(effort_));
    effortSlider_->setVisible(efforts.size() > 1);
    effortScale_->setVisible(efforts.size() > 1);
    highLabel_->setText(effortLabel(efforts.first()));
    maxLabel_->setText(effortLabel(efforts.last()));
  }
  auto label = modelLabel();
  if (!effort_.isEmpty()) label += QStringLiteral(" · ") + effortLabel(effort_);
  setToolTip(label);
  setAccessibleName(tr("选择模型和思考强度：%1").arg(label));
  updateGeometry();
  update();
}

QSize ModelPicker::sizeHint() const
{
  const QFontMetrics metrics(font());
  const int effortWidth = effort_.isEmpty() ? 0 : metrics.horizontalAdvance(effortLabel(effort_)) + 15;
  return {qBound(120, metrics.horizontalAdvance(modelLabel()) + effortWidth + 34, 310), 28};
}

void ModelPicker::openMenu()
{
  if (!isEnabled() || !hasModels()) return;
  const QRect anchor(mapToGlobal(QPoint()), size());
  const QRect appBounds(window()->mapToGlobal(QPoint()), window()->size());
  const QRect available = screen() ? appBounds.intersected(screen()->availableGeometry()) : appBounds;
  const QRect bounds = available.adjusted(8, 8, -8, -8);
  if (bounds.isEmpty()) return;
  constexpr int gap = 8;
  const int above = anchor.top() - bounds.top() - gap;
  const int below = bounds.bottom() - anchor.bottom() - gap;
  menu_->setFixedWidth(qMax(1, qMin(296, bounds.width())));
  menu_->setMaximumHeight(QWIDGETSIZE_MAX);
  const int preferredHeight = qMin(360, menu_->sizeHint().height());
  const bool openAbove = above >= preferredHeight || above > below;
  const int height = qBound(1, openAbove ? above : below, preferredHeight);
  menu_->setMaximumHeight(height);
  const int left = qBound(bounds.left(), anchor.right() - menu_->width() + 1, bounds.right() - menu_->width() + 1);
  const int top = openAbove ? anchor.top() - gap - height : anchor.bottom() + gap + 1;
  menu_->popup(QPoint(left, top));
}

void ModelPicker::keyPressEvent(QKeyEvent* event)
{
  if (event->key() == Qt::Key_Down || event->key() == Qt::Key_Up ||
      event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
    openMenu();
    return;
  }
  QPushButton::keyPressEvent(event);
}

void ModelPicker::paintEvent(QPaintEvent* event)
{
  QPushButton::paintEvent(event);
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  const auto& theme = chatTheme(window()->property("darkTheme").toBool());
  const auto color = QColor(isEnabled() ? theme.secondary : theme.disabled);
  int right = width() - 24;
  if (!effort_.isEmpty()) {
    const auto label = effortLabel(effort_);
    QFont badgeFont = font();
    badgeFont.setWeight(QFont::DemiBold);
    badgeFont.setPixelSize(11);
    painter.setFont(badgeFont);
    const int labelWidth = QFontMetrics(badgeFont).horizontalAdvance(label) + 10;
    const QRect badge(right - labelWidth, (height() - 16) / 2, labelWidth, 16);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(theme.active));
    painter.drawRoundedRect(badge, 4, 4);
    painter.setPen(QColor(isEnabled() ? theme.text : theme.disabled));
    painter.drawText(badge, Qt::AlignCenter, label);
    right = badge.left() - 6;
  }
  painter.setPen(color);
  painter.setFont(font());
  const QRect title(9, 0, qMax(0, right - 9), height());
  painter.drawText(title, Qt::AlignVCenter,
                   fontMetrics().elidedText(modelLabel(), Qt::ElideRight, title.width()));
  painter.setPen(QPen(color, 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  const QPointF center(width() - 12, height() / 2.0);
  const qreal direction = menu_->isVisible() ? -1 : 1;
  painter.drawPolyline(QPolygonF{center + QPointF(-3.5, -1.5 * direction), center + QPointF(0, 2 * direction),
                                 center + QPointF(3.5, -1.5 * direction)});
}
