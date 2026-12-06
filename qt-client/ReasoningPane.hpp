#pragma once

#include <QWidget>

#include <functional>

class ChatTranscript;
class QPushButton;

class ReasoningPane : public QWidget {
public:
  ReasoningPane(QWidget* parent, std::function<void()> toggle, std::function<void()> relayout);

  void updateContent(const QString& heading, const QString& text, bool expanded, bool live);
  void appendDelta(const QString& text);
  int paneHeight() const;

private:
  void createBody();
  void renderBody();
  void fitBody();
  void userScrolled(int before, int after);

  QPushButton* summary_;
  ChatTranscript* body_ = nullptr;
  std::function<void()> relayout_;
  QString text_;
  bool expanded_ = false;
  bool live_ = false;
  bool dark_ = false;
  bool adjusting_ = false;
  bool follow_ = false;
};
