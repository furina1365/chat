#pragma once

#include <QListWidget>
#include <QPersistentModelIndex>

QString conversationTitleError(const QString& title);

class ConversationList : public QListWidget {
  Q_OBJECT

public:
  explicit ConversationList(QWidget* parent = nullptr);

  QListWidgetItem* findConversation(const QString& id) const;
  QListWidgetItem* upsert(const QString& id, const QString& title, qint64 updatedAt);
  void editTitle(QListWidgetItem* item);

signals:
  void titleSubmitted(const QString& id, const QString& title);
  void titleRejected(const QString& reason);
  void deleteRequested(const QString& id);

protected:
  void mousePressEvent(QMouseEvent* event) override;
  void mouseReleaseEvent(QMouseEvent* event) override;
  bool viewportEvent(QEvent* event) override;

private:
  QPersistentModelIndex pressedRow_;
  int pressedAction_ = 0;
};
