#include "ReasoningPane.hpp"

#include "ChatTheme.hpp"
#include "ChatTranscript.hpp"

#include <QAbstractTextDocumentLayout>
#include <QDesktopServices>
#include <QKeyEvent>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextBlock>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QtMath>

#include <utility>

namespace {

constexpr int kMaximumBodyHeight = 280;
constexpr int kFollowDistance = 40;

class ReasoningToggle : public QPushButton {
public:
  using QPushButton::QPushButton;

protected:
  void keyPressEvent(QKeyEvent* event) override
  {
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
      if (!event->isAutoRepeat()) click();
      event->accept();
      return;
    }
    QPushButton::keyPressEvent(event);
  }
};

class ReasoningBody : public ChatTranscript {
public:
  ReasoningBody(QWidget* parent, std::function<void(int, int)> scrolled)
      : ChatTranscript(parent), scrolled_(std::move(scrolled)) {}

protected:
  void wheelEvent(QWheelEvent* event) override
  {
    const int before = verticalScrollBar()->value();
    ChatTranscript::wheelEvent(event);
    scrolled_(before, verticalScrollBar()->value());
    event->accept();
  }

  void keyPressEvent(QKeyEvent* event) override
  {
    const int before = verticalScrollBar()->value();
    ChatTranscript::keyPressEvent(event);
    scrolled_(before, verticalScrollBar()->value());
  }

private:
  std::function<void(int, int)> scrolled_;
};

}  // namespace

ReasoningPane::ReasoningPane(QWidget* parent, std::function<void()> toggle, std::function<void()> relayout)
    : QWidget(parent), summary_(new ReasoningToggle(this)), relayout_(std::move(relayout))
{
  auto* column = new QVBoxLayout(this);
  column->setContentsMargins(0, 0, 0, 0);
  column->setSpacing(8);
  summary_->setObjectName("reasoningToggle");
  summary_->setCheckable(true);
  summary_->setCursor(Qt::PointingHandCursor);
  column->addWidget(summary_, 0, Qt::AlignLeft);
  connect(summary_, &QPushButton::clicked, this, std::move(toggle));
}

void ReasoningPane::createBody()
{
  body_ = new ReasoningBody(this, [this](int before, int after) { userScrolled(before, after); });
  body_->setObjectName("reasoningContent");
  body_->setAccessibleName(tr("思考过程"));
  body_->document()->setDocumentMargin(10);
  layout()->addWidget(body_);
  connect(body_, &ChatTranscript::richChanged, this, &ReasoningPane::renderBody);
  connect(body_, &ChatTranscript::anchorClicked, this, [this](const QUrl& link) {
    if (link.scheme() == "chat-code") body_->copyCode(link.path());
    else if (link.scheme() == "chat-artifact") body_->toggleArtifact(link.path());
    else if (link.scheme() == "http" || link.scheme() == "https" || link.scheme() == "mailto") {
      QDesktopServices::openUrl(link);
    }
  });
  auto* scroll = body_->verticalScrollBar();
  connect(scroll, &QScrollBar::actionTriggered, this, [this, scroll] {
    userScrolled(scroll->value(), scroll->sliderPosition());
  });
  connect(scroll, &QScrollBar::rangeChanged, this, [this, scroll](int, int maximum) {
    if (expanded_ && follow_) scroll->setValue(maximum);
  });
  connect(body_->document()->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged,
          this, [this] { if (!adjusting_) fitBody(); });
}

void ReasoningPane::userScrolled(int before, int after)
{
  if (!expanded_ || !live_ || adjusting_ || before == after) return;
  follow_ = after > before && body_->verticalScrollBar()->maximum() - after <= kFollowDistance;
  body_->setLiveFollow(follow_);
}

int ReasoningPane::paneHeight() const
{
  return summary_->sizeHint().height() + (expanded_ && body_ ? layout()->spacing() + body_->height() : 0);
}

void ReasoningPane::updateContent(const QString& heading, const QString& text, bool expanded, bool live)
{
  summary_->setAccessibleName(heading);
  summary_->setChecked(expanded);
  summary_->setText((expanded ? QStringLiteral("⌄  ") : QStringLiteral("›  ")) + heading);
  if (!expanded) {
    expanded_ = false;
    live_ = live;
    if (body_) body_->hide();
    return;
  }

  const bool opening = !expanded_;
  const bool dark = window()->property("darkTheme").toBool();
  const bool formatChanged = live_ != live || dark_ != dark;
  expanded_ = true;
  if (!body_) createBody();
  const bool continueFollowing = live_ && follow_;
  live_ = live;
  dark_ = dark;
  if (opening) {
    const QScopedValueRollback adjusting(adjusting_, true);
    body_->verticalScrollBar()->setValue(0);
    follow_ = live_;
  }

  if (!opening && !formatChanged && live_ && text.startsWith(text_)) {
    if (text.size() > text_.size()) appendDelta(text.mid(text_.size()));
  } else if (opening || formatChanged || text != text_) {
    text_ = text;
    if (!opening && continueFollowing) follow_ = true;
    renderBody();
  }
  if (!live_) follow_ = false;
  body_->show();
}

void ReasoningPane::renderBody()
{
  if (!expanded_ || !body_) return;
  auto* scroll = body_->verticalScrollBar();
  const int previous = scroll->value();
  const auto readingPosition = body_->cursorForPosition(QPoint(10, 2));
  const auto readingLine = previous > 0 && !follow_ ? readingPosition.block().text().trimmed() : QString{};
  const int readingTop = body_->cursorRect(readingPosition).top();
  {
    const QScopedValueRollback adjusting(adjusting_, true);
    body_->clear();
    QTextCursor cursor(body_->document());
    if (live_) {
      body_->setLiveFollow(follow_);
      body_->beginLiveMarkdown(cursor, text_, QStringLiteral("reasoning"));
    } else {
      body_->insertAssistantMarkdown(cursor, text_);
    }
  }
  fitBody();
  if (!follow_) {
    const auto matched = readingLine.isEmpty() ? QTextCursor{} : body_->document()->find(readingLine);
    scroll->setValue(matched.isNull() ? previous : scroll->value() + body_->cursorRect(matched).top() - readingTop);
  }
}

void ReasoningPane::appendDelta(const QString& text)
{
  if (!expanded_ || !body_ || text.isEmpty()) return;
  text_ += text;
  if (!live_) {
    renderBody();
    return;
  }
  const int previous = body_->verticalScrollBar()->value();
  {
    const QScopedValueRollback adjusting(adjusting_, true);
    body_->appendLiveMarkdown(text);
  }
  fitBody();
  if (!follow_) body_->verticalScrollBar()->setValue(previous);
}

void ReasoningPane::fitBody()
{
  if (!expanded_) return;
  const QScopedValueRollback adjusting(adjusting_, true);
  const int height = qBound(34, qCeil(body_->document()->size().height()) + 2 * body_->frameWidth(), kMaximumBodyHeight);
  if (body_->height() != height) {
    body_->setFixedHeight(height);
    relayout_();
  }
  if (follow_) body_->verticalScrollBar()->setValue(body_->verticalScrollBar()->maximum());
}
