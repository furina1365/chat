#pragma once

#include <QList>
#include <QPushButton>
#include <QStringList>

class QAction;
class QJsonArray;
class QLabel;
class QMenu;
class QSlider;
class QWidgetAction;

struct ModelChoice {
  QString provider;
  QString model;
  QString reasoningEffort;
};

class ModelPicker : public QPushButton {
  Q_OBJECT

public:
  explicit ModelPicker(QWidget* parent = nullptr);

  void setModels(const QJsonArray& models);
  void setSelection(const ModelChoice& choice);
  ModelChoice selection() const;
  bool hasModels() const { return !models_.isEmpty(); }
  QSize sizeHint() const override;

signals:
  void selectionEdited();

protected:
  void keyPressEvent(QKeyEvent* event) override;
  void paintEvent(QPaintEvent* event) override;

private:
  struct Model {
    QString provider;
    QString name;
    QStringList efforts;
  };

  QString modelLabel() const;
  void syncControls();
  void openMenu();

  QList<Model> models_;
  QList<QAction*> modelActions_;
  int selected_ = -1;
  QString effort_;

  QMenu* menu_ = nullptr;
  QWidgetAction* effortAction_ = nullptr;
  QAction* modelSection_ = nullptr;
  QLabel* effortValue_ = nullptr;
  QSlider* effortSlider_ = nullptr;
  QWidget* effortScale_ = nullptr;
  QLabel* highLabel_ = nullptr;
  QLabel* maxLabel_ = nullptr;
};
