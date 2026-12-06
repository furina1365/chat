#include "ConversationList.hpp"

#include "ChatTheme.hpp"

#include <QCursor>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QShortcut>
#include <QStyledItemDelegate>
#include <QTextDocument>
#include <QTimer>
#include <QToolTip>

QString conversationTitleError(const QString& title)
{
  if (title.isEmpty()) return QObject::tr("请输入对话标题。");
  if (title.toUtf8().size() > 256) return QObject::tr("对话标题须为 1–256 字节。");
  return {};
}

namespace {

constexpr int kUpdatedAt = Qt::UserRole + 1;
constexpr int kActionWidth = 25;
enum RowAction { NoAction, Rename, Delete };

QRect actionRect(const QRect& row, int action)
{
  return QRect(row.right() - 3 - kActionWidth * (action == Rename ? 2 : 1),
               row.top() + 2, kActionWidth, row.height() - 4);
}

int actionAt(const QRect& row, const QPoint& position)
{
  if (actionRect(row, Rename).contains(position)) return Rename;
  if (actionRect(row, Delete).contains(position)) return Delete;
  return NoAction;
}

class ConversationRow : public QListWidgetItem {
public:
  using QListWidgetItem::QListWidgetItem;

  bool operator<(const QListWidgetItem& other) const override
  {
    const auto updated = data(kUpdatedAt).toLongLong();
    const auto otherUpdated = other.data(kUpdatedAt).toLongLong();
    if (updated != otherUpdated) return updated < otherUpdated;
    const auto id = data(Qt::UserRole).toString();
    const auto otherId = other.data(Qt::UserRole).toString();
    return id.size() == otherId.size() ? id < otherId : id.size() < otherId.size();
  }
};

class RowEditor : public QStyledItemDelegate {
public:
  explicit RowEditor(ConversationList* list) : QStyledItemDelegate(list), list_(list) {}

  QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
  {
    return {0, qMax(32, option.fontMetrics.height() + 12)};
  }

  QWidget* createEditor(QWidget* parent, const QStyleOptionViewItem&, const QModelIndex&) const override
  {
    auto* editor = new QLineEdit(parent);
    editor->setObjectName("sidebarRenameInput");
    editor->setAccessibleName(tr("对话标题"));
    return editor;
  }

  void setModelData(QWidget* editor, QAbstractItemModel*, const QModelIndex& index) const override
  {
    const auto title = static_cast<QLineEdit*>(editor)->text().trimmed();
    if (!title.isEmpty() && title != index.data().toString()) {
      emit list_->titleSubmitted(index.data(Qt::UserRole).toString(), title);
    }
  }

  bool eventFilter(QObject* object, QEvent* event) override
  {
    auto* editor = qobject_cast<QLineEdit*>(object);
    if (!editor) return QStyledItemDelegate::eventFilter(object, event);
    bool submit = false;
    if (event->type() == QEvent::KeyPress) {
      const int key = static_cast<QKeyEvent*>(event)->key();
      submit = key == Qt::Key_Return || key == Qt::Key_Enter;
    }
    const auto title = editor->text().trimmed();
    const bool blur = event->type() == QEvent::FocusOut && !title.isEmpty() && editor->isVisible();
    if (submit || blur) {
      const auto error = conversationTitleError(title);
      if (!error.isEmpty()) {
        emit list_->titleRejected(error);
        if (blur) QTimer::singleShot(0, editor, [editor] { if (editor->isVisible()) editor->setFocus(); });
        return true;
      }
    }
    return QStyledItemDelegate::eventFilter(object, event);
  }

  void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
  {
    const auto row = option.rect.adjusted(1, 1, -2, -1);
    const bool selected = option.state.testFlag(QStyle::State_Selected);
    const bool focused = option.state.testFlag(QStyle::State_HasFocus) &&
                         option.state.testFlag(QStyle::State_KeyboardFocusChange);
    const bool hovered = option.state.testFlag(QStyle::State_MouseOver);
    const bool actions = option.state.testFlag(QStyle::State_Enabled) && (hovered || focused);
    const auto& theme = chatTheme(list_->window()->property("darkTheme").toBool());

    painter->save();
    painter->setClipRect(option.rect);
    painter->setRenderHint(QPainter::Antialiasing);
    painter->setPen(focused ? QPen(QColor(theme.muted)) : QPen(Qt::NoPen));
    if (selected || hovered || focused) {
      painter->setBrush(QColor(selected ? theme.active : theme.hover));
      painter->drawRoundedRect(row, 7, 7);
    }
    QFont font = option.font;
    if (selected) font.setWeight(QFont::DemiBold);
    const auto title = row.adjusted(8, 0, actions ? -(2 * kActionWidth + 6) : -8, 0);
    painter->setFont(font);
    painter->setPen(QColor(selected ? theme.text : theme.secondary));
    painter->drawText(title, Qt::AlignVCenter,
                      QFontMetrics(font).elidedText(index.data().toString(), Qt::ElideRight, title.width()));

    if (actions) {
      const QPoint point = list_->viewport()->mapFromGlobal(QCursor::pos());
      for (const int action : {Rename, Delete}) {
        const QRect target = actionRect(option.rect, action);
        const bool active = target.contains(point);
        if (active) {
          painter->setPen(Qt::NoPen);
          painter->setBrush(QColor(theme.subtle));
          painter->drawRoundedRect(target.adjusted(1, 1, -1, -1), 5, 5);
        }
        painter->save();
        painter->translate(target.center());
        painter->setPen(QPen(QColor(action == Delete && active ? theme.error : theme.muted),
                             1.15, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter->setBrush(Qt::NoBrush);
        if (action == Rename) {
          painter->drawPolygon(QPolygonF{{-5, 4}, {-4, 0}, {2, -6}, {5, -3}, {-1, 3}});
          painter->drawLine(QPointF(1, -5), QPointF(4, -2));
        } else {
          painter->drawLine(QPointF(-5, -3), QPointF(5, -3));
          painter->drawPolyline(QPolygonF{{-3.5, -3}, {-3, 5}, {3, 5}, {3.5, -3}});
          painter->drawPolyline(QPolygonF{{-2, -3}, {-2, -5}, {2, -5}, {2, -3}});
        }
        painter->restore();
      }
    }
    painter->restore();
  }

private:
  ConversationList* list_;
};

}  // namespace

ConversationList::ConversationList(QWidget* parent) : QListWidget(parent)
{
  setObjectName("conversationHistory");
  setAccessibleName(tr("最近对话"));
  setItemDelegate(new RowEditor(this));
  setEditTriggers(QAbstractItemView::NoEditTriggers);
  setMouseTracking(true);
  setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
  setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  setContextMenuPolicy(Qt::CustomContextMenu);
  connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint& point) {
    auto* item = itemAt(point);
    if (!item) return;
    const auto id = item->data(Qt::UserRole).toString();
    QMenu menu(this);
    auto* rename = menu.addAction(tr("重命名"));
    auto* remove = menu.addAction(tr("删除对话"));
    const auto* chosen = menu.exec(viewport()->mapToGlobal(point));
    if (chosen == rename) editTitle(findConversation(id));
    else if (chosen == remove) emit deleteRequested(id);
  });
  auto* rename = new QShortcut(QKeySequence(Qt::Key_F2), this);
  rename->setContext(Qt::WidgetShortcut);
  connect(rename, &QShortcut::activated, this, [this] { editTitle(currentItem()); });
}

QListWidgetItem* ConversationList::findConversation(const QString& id) const
{
  for (int row = 0; row < count(); ++row) {
    if (item(row)->data(Qt::UserRole).toString() == id) return item(row);
  }
  return nullptr;
}

QListWidgetItem* ConversationList::upsert(const QString& id, const QString& title, qint64 updatedAt)
{
  auto* entry = findConversation(id);
  if (!entry) {
    entry = new ConversationRow(this);
    entry->setData(Qt::UserRole, id);
    entry->setFlags(entry->flags() | Qt::ItemIsEditable);
  }
  entry->setText(title);
  entry->setData(kUpdatedAt, updatedAt);
  entry->setToolTip(Qt::convertFromPlainText(title));
  return entry;
}

void ConversationList::editTitle(QListWidgetItem* item)
{
  if (item && isEnabled()) editItem(item);
}

void ConversationList::mousePressEvent(QMouseEvent* event)
{
  const auto index = indexAt(event->position().toPoint());
  if (event->button() == Qt::LeftButton && index.isValid()) {
    pressedAction_ = actionAt(visualRect(index), event->position().toPoint());
    if (pressedAction_ != NoAction) {
      pressedRow_ = index;
      event->accept();
      return;
    }
  }
  QListWidget::mousePressEvent(event);
}

void ConversationList::mouseReleaseEvent(QMouseEvent* event)
{
  if (event->button() == Qt::LeftButton && pressedAction_ != NoAction) {
    const auto index = indexAt(event->position().toPoint());
    const int action = pressedAction_;
    pressedAction_ = NoAction;
    if (index.isValid() && index == pressedRow_ && actionAt(visualRect(index), event->position().toPoint()) == action) {
      if (action == Rename) editTitle(item(index.row()));
      else emit deleteRequested(index.data(Qt::UserRole).toString());
    }
    pressedRow_ = QPersistentModelIndex();
    event->accept();
    return;
  }
  QListWidget::mouseReleaseEvent(event);
}

bool ConversationList::viewportEvent(QEvent* event)
{
  if (event->type() == QEvent::ToolTip) {
    const auto* help = static_cast<QHelpEvent*>(event);
    const auto index = indexAt(help->pos());
    const int action = index.isValid() ? actionAt(visualRect(index), help->pos()) : NoAction;
    if (action != NoAction) {
      QToolTip::showText(help->globalPos(), action == Rename ? tr("重命名") : tr("删除对话"), this);
      return true;
    }
  }
  return QListWidget::viewportEvent(event);
}
