#include "ChatTranscript.hpp"

#include "ChatRenderer.hpp"
#include "ChatTheme.hpp"
#include "ChatTranscriptFormat.hpp"

#include <QJsonObject>
#include <QScrollBar>
#include <QTextBlock>
#include <QTimer>
#include <QtMath>

#include <limits>

namespace {

bool hasMarkdown(const QString& text)
{
  static const QString syntax = QStringLiteral("#*_`~[>|");
  for (const auto character : text) {
    if (syntax.contains(character)) return true;
  }
  return false;
}

}  // namespace

void ChatTranscript::beginLiveMarkdown(QTextCursor& cursor, const QString& text, const QString& messageKey)
{
  liveMarkdown_.start = cursor;
  liveMarkdown_.start.setKeepPositionOnInsert(true);
  liveMarkdown_.block = cursor.blockFormat();
  liveMarkdown_.prose.setForeground(palette().color(QPalette::Text));
  liveMarkdown_.key = messageKey;
  appendLiveMarkdown(text);
  refreshLiveMarkdown(false);
}

void ChatTranscript::appendLiveMarkdown(const QString& text)
{
  if (liveMarkdown_.start.isNull() || text.isEmpty()) return;
  if (!liveMarkdown_.rich) liveMarkdown_.rich = hasRichMarkup(liveMarkdown_.source.right(2) + text);
  liveMarkdown_.wantsMarkdown = liveMarkdown_.rich || liveMarkdown_.wantsMarkdown || hasMarkdown(text);
  liveMarkdown_.source += text;

  // Show the first chunks immediately. Later updates replace the formatted snapshot as a unit.
  if (liveMarkdown_.painted.isEmpty()) {
    auto* scroll = verticalScrollBar();
    const int previous = scroll->value();
    const bool follow = liveFollow_.value_or(turnAnchor_ < 0 && scroll->maximum() - previous <= 12);
    QTextCursor end(document());
    end.movePosition(QTextCursor::End);
    end.insertText(text, liveMarkdown_.prose);
    if (turnAnchor_ >= 0) setTurnAnchor(turnAnchor_);
    scroll->setValue(follow ? scroll->maximum() : previous);
  }
  scheduleLiveMarkdown();
}

void ChatTranscript::setLiveFollow(bool follow)
{
  liveFollow_ = follow;
}

void ChatTranscript::scheduleLiveMarkdown()
{
  if (liveMarkdown_.start.isNull() || !liveMarkdown_.wantsMarkdown || liveMarkdownTimer_->isActive()) return;
  // Coalesce token bursts, with more time between full Markdown parses of long replies.
  liveMarkdownTimer_->start(qMin(240, 55 + static_cast<int>(liveMarkdown_.source.size() / 2048)));
}

void ChatTranscript::refreshLiveMarkdown(bool submit)
{
  if (liveMarkdown_.start.isNull() || !liveMarkdown_.wantsMarkdown) return;
  const auto activeSelection = textCursor();
  if (activeSelection.hasSelection() && activeSelection.selectionEnd() > liveMarkdown_.start.position()) return;

  if (!liveMarkdown_.rich || !renderer_->isAvailable()) {
    if ((submit || !renderer_->isAvailable()) && liveMarkdown_.source != liveMarkdown_.painted) {
      paintLiveMarkdown(liveMarkdown_.source, nullptr);
    }
    return;
  }

  const auto& theme = chatTheme(window()->property("darkTheme").toBool());
  const QColor color(theme.text);
  const int pixels = mathPixels();
  if (submit) renderer_->requestLive(liveMarkdown_.key, liveMarkdown_.source, color, pixels);
  const auto* result = renderer_->liveResult(liveMarkdown_.key, color, pixels);
  if (result && liveMarkdown_.source.startsWith(result->source) &&
      (result->source != liveMarkdown_.painted || !liveMarkdown_.paintedRich)) {
    paintLiveMarkdown(result->source, &result->data);
  }
}

void ChatTranscript::paintLiveMarkdown(const QString& source, const QJsonObject* result)
{
  auto* scroll = verticalScrollBar();
  const int previous = scroll->value();
  const bool follow = liveFollow_.value_or(turnAnchor_ < 0 && scroll->maximum() - previous <= 12);
  const QPoint visibleOrigin(qRound(document()->documentMargin()) + 4, 2);
  QString readingLine;
  int readingTop = 0;
  if (!follow) {
    auto block = cursorForPosition(visibleOrigin).block();
    if (block.position() >= liveMarkdown_.start.position()) {
      for (; block.isValid(); block = block.next()) {
        readingTop = cursorRect(QTextCursor(block)).top();
        if (readingTop >= viewport()->height()) break;
        if (block.blockFormat().intProperty(transcriptFormat::kCodeEdges) & transcriptFormat::kCodeStart) continue;
        const auto line = block.text().trimmed().left(96);
        if (line.isEmpty() || line.contains(QChar::ObjectReplacementCharacter)) continue;
        readingLine = line;
        break;
      }
    }
  }

  QTextCursor output(document());
  output.setPosition(liveMarkdown_.start.position());
  output.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
  output.beginEditBlock();
  output.removeSelectedText();
  output.setBlockFormat(liveMarkdown_.block);
  output.setCharFormat(liveMarkdown_.prose);
  clearMarkdownResources(liveResources_);
  if (!insertRichMarkdown(output, result, liveMarkdown_.key, liveResources_)) {
    insertNativeMarkdown(output, source, liveResources_);
  }
  output.endEditBlock();
  liveMarkdown_.painted = source;
  liveMarkdown_.paintedRich = result != nullptr;

  if (turnAnchor_ >= 0) setTurnAnchor(turnAnchor_);
  if (follow) {
    scroll->setValue(scroll->maximum());
  } else {
    scroll->setValue(previous);
    if (readingLine.isEmpty()) return;
    auto near = cursorForPosition(visibleOrigin);
    near.movePosition(QTextCursor::StartOfBlock);
    const auto forward = document()->find(readingLine, near);
    const auto backward = document()->find(readingLine, near, QTextDocument::FindBackward);
    const auto distance = [&](const QTextCursor& match) {
      if (match.isNull() || match.selectionStart() < liveMarkdown_.start.position()) return std::numeric_limits<int>::max();
      return qAbs(cursorRect(match).top() - readingTop);
    };
    const auto& matched = distance(backward) < distance(forward) ? backward : forward;
    if (distance(matched) < viewport()->height() ||
        (distance(matched) != std::numeric_limits<int>::max() && liveMarkdown_.source.count(readingLine) == 1)) {
      scroll->setValue(scroll->value() + cursorRect(matched).top() - readingTop);
    }
  }
}
