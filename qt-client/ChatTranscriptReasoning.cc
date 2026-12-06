#include "ChatTranscript.hpp"

#include "ReasoningPane.hpp"

#include <QAbstractTextDocumentLayout>
#include <QScrollBar>
#include <QTextBlock>
#include <QtMath>

#include <utility>

namespace {

int reasoningWidth(const QTextBrowser& transcript)
{
  return qMax(1, transcript.viewport()->width() - qRound(2 * transcript.document()->documentMargin()));
}

}  // namespace

void ChatTranscript::insertReasoning(QTextCursor& cursor, const QString& id, const QString& heading, const QString& text,
                                   bool expanded, bool live)
{
  if (id.isEmpty()) return;
  auto& view = reasoningViews_[id];
  if (!view.pane) {
    view.pane = new ReasoningPane(viewport(), [this, id] { emit reasoningToggled(id); },
                                 [this] { schedulePreviewLayout(); });
  }
  const int width = reasoningWidth(*this);
  view.pane->setFixedWidth(width);
  view.pane->updateContent(heading, text, expanded, live);

  QTextBlockFormat block;
  block.setTopMargin(8);
  block.setBottomMargin(6);
  if (cursor.block().text().isEmpty()) cursor.setBlockFormat(block);
  else cursor.insertBlock(block, QTextCharFormat{});

  const QUrl resource("chat-ui:/reasoning-space");
  if (!document()->resource(QTextDocument::ImageResource, resource).isValid()) {
    QImage pixel(1, 1, QImage::Format_ARGB32_Premultiplied);
    pixel.fill(Qt::transparent);
    document()->addResource(QTextDocument::ImageResource, resource, pixel);
  }
  QTextImageFormat space;
  space.setName(resource.toString());
  space.setWidth(width);
  space.setHeight(view.pane->paneHeight());
  view.slot = cursor;
  view.slot.setKeepPositionOnInsert(true);
  cursor.insertImage(space);
  schedulePreviewLayout();
}

void ChatTranscript::appendReasoningDelta(const QString& id, const QString& text)
{
  const auto view = reasoningViews_.constFind(id);
  if (view != reasoningViews_.constEnd() && !view->slot.isNull()) view->pane->appendDelta(text);
}

void ChatTranscript::clearReasoningLayout()
{
  for (auto& view : reasoningViews_) view.slot = {};
  schedulePreviewLayout();
}

void ChatTranscript::removeReasoningPanes()
{
  const auto views = std::exchange(reasoningViews_, {});
  for (const auto& view : views) delete view.pane;
}

void ChatTranscript::layoutReasoning()
{
  auto* scroll = verticalScrollBar();
  const int previousScroll = scroll->value();
  const int width = reasoningWidth(*this);
  auto* layout = document()->documentLayout();
  bool resized = false;
  for (auto it = reasoningViews_.begin(); it != reasoningViews_.end();) {
    auto& view = it.value();
    if (view.slot.isNull()) {
      auto* pane = view.pane;
      it = reasoningViews_.erase(it);
      delete pane;
      continue;
    }
    view.pane->setFixedWidth(width);
    const int height = view.pane->paneHeight();
    QTextCursor image(document());
    image.setPosition(view.slot.position());
    image.setPosition(view.slot.position() + 1, QTextCursor::KeepAnchor);
    auto format = image.charFormat().toImageFormat();
    if (format.width() != width || format.height() != height) {
      format.setWidth(width);
      format.setHeight(height);
      image.setCharFormat(format);
      resized = true;
    }
    ++it;
  }
  if (resized) {
    if (turnAnchor_ >= 0) setTurnAnchor(turnAnchor_);
    scroll->setValue(previousScroll);
  }
  for (const auto& view : reasoningViews_) {
    const auto bounds = layout->blockBoundingRect(view.slot.block());
    view.pane->setGeometry(cursorRect(view.slot).left(), qRound(bounds.top()) - scroll->value(),
                           width, view.pane->paneHeight());
    view.pane->show();
  }
}
