#include "ChatTranscript.hpp"

#include "ChatRenderer.hpp"
#include "ChatTheme.hpp"
#include "ChatTranscriptFormat.hpp"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QClipboard>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QTextTable>
#include <QTimer>
#include <QtMath>

using namespace transcriptFormat;

void transcriptFormat::stripInternalLinks(QTextDocument& markdown)
{
  // Markdown links are external content. Only the transcript can issue client actions.
  struct Anchor {
    int position;
    int length;
    QTextCharFormat format;
  };
  QList<Anchor> anchors;
  for (auto block = markdown.begin(); block.isValid(); block = block.next()) {
    for (auto it = block.begin(); !it.atEnd(); ++it) {
      const auto fragment = it.fragment();
      auto format = fragment.charFormat();
      if (!format.isAnchor()) continue;
      const auto scheme = QUrl(format.anchorHref()).scheme();
      if (scheme == "http" || scheme == "https" || scheme == "mailto") continue;
      format.setAnchor(false);
      format.clearProperty(QTextFormat::AnchorHref);
      format.clearProperty(QTextFormat::AnchorName);
      anchors.append({fragment.position(), fragment.length(), format});
    }
  }
  QTextCursor cursor(&markdown);
  for (const auto& anchor : anchors) {
    cursor.setPosition(anchor.position);
    cursor.setPosition(anchor.position + anchor.length, QTextCursor::KeepAnchor);
    cursor.setCharFormat(anchor.format);
  }
}

namespace {

constexpr int kBubbleWidth = QTextFormat::UserProperty + 1;
constexpr qreal kBubbleHorizontalPadding = 14;
constexpr qreal kBubbleVerticalPadding = 9;
constexpr qreal kMessageGap = 18;

class TranscriptDocument : public QTextDocument {
public:
  using QTextDocument::QTextDocument;

protected:
  QVariant loadResource(int, const QUrl&) override { return {}; }
};

bool sameCodeRun(const QTextBlockFormat& a, const QTextBlockFormat& b)
{
  return b.hasProperty(QTextFormat::BlockCodeLanguage) &&
         a.stringProperty(QTextFormat::BlockCodeLanguage) == b.stringProperty(QTextFormat::BlockCodeLanguage) &&
         a.stringProperty(QTextFormat::BlockCodeFence) == b.stringProperty(QTextFormat::BlockCodeFence) &&
         a.intProperty(QTextFormat::BlockQuoteLevel) == b.intProperty(QTextFormat::BlockQuoteLevel) &&
         a.indent() == b.indent();
}

QPainterPath bubbleShape(const QRectF& rect)
{
  const auto large = qMin(14.0, qMin(rect.width(), rect.height()) / 2);
  const auto small = qMin(4.0, large);
  const auto left = rect.left();
  const auto top = rect.top();
  const auto right = rect.right();
  const auto bottom = rect.bottom();
  QPainterPath shape;
  shape.moveTo(left + large, top);
  shape.lineTo(right - large, top);
  shape.quadTo(right, top, right, top + large);
  shape.lineTo(right, bottom - small);
  shape.quadTo(right, bottom, right - small, bottom);
  shape.lineTo(left + large, bottom);
  shape.quadTo(left, bottom, left, bottom - large);
  shape.lineTo(left, top + large);
  shape.quadTo(left, top, left + large, top);
  shape.closeSubpath();
  return shape;
}

}  // namespace

ChatTranscript::ChatTranscript(QWidget* parent)
    : QTextBrowser(parent), renderer_(new ChatRenderer(this)), liveMarkdownTimer_(new QTimer(this))
{
  setDocument(new TranscriptDocument(this));
  document()->setDocumentMargin(20);
  setOpenLinks(false);
  setOpenExternalLinks(false);
  connect(renderer_, &ChatRenderer::rendered, this, &ChatTranscript::richChanged);
  liveResources_.codePrefix = QStringLiteral("live-");
  liveMarkdownTimer_->setSingleShot(true);
  connect(liveMarkdownTimer_, &QTimer::timeout, this, [this] { refreshLiveMarkdown(true); });
  connect(renderer_, &ChatRenderer::liveRendered, this, [this] { refreshLiveMarkdown(false); });
  connect(this, &QTextBrowser::selectionChanged, this, &ChatTranscript::scheduleLiveMarkdown);
  connect(verticalScrollBar(), &QScrollBar::valueChanged, this, &ChatTranscript::schedulePreviewLayout);
  connect(horizontalScrollBar(), &QScrollBar::valueChanged, this, &ChatTranscript::schedulePreviewLayout);
  connect(document()->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged,
          this, &ChatTranscript::schedulePreviewLayout);
}

void ChatTranscript::clear()
{
  liveMarkdownTimer_->stop();
  liveMarkdown_ = {};
  renderer_->cancelQueuedLive();
  clearMarkdownResources(historyMarkdown_);
  clearMarkdownResources(liveResources_);
  clearReasoningLayout();
  QTextBrowser::clear();
  setTurnAnchor(-1);
}

bool ChatTranscript::copyCode(const QString& id) const
{
  const auto& copies = id.startsWith(liveResources_.codePrefix) ? liveResources_.codeCopies : historyMarkdown_.codeCopies;
  const auto code = copies.constFind(id);
  if (code == copies.constEnd()) return false;
  QApplication::clipboard()->setText(code.value());
  return true;
}

QString ChatTranscript::MarkdownResources::rememberCode(const QString& source)
{
  const auto id = codePrefix + QString::number(codeCopies.size());
  codeCopies.insert(id, source);
  return id;
}

void ChatTranscript::insertReplyIcon(QTextCursor& cursor, ReplyIcon icon, const QTextCharFormat& action)
{
  const bool arrow = icon == ReplyIcon::Previous || icon == ReplyIcon::Next;
  const int size = arrow ? 22 : 26;
  const auto color = action.foreground().color();
  const auto scale = devicePixelRatioF();
  const QUrl key(QStringLiteral("chat-ui:/%1/%2/%3").arg(static_cast<int>(icon)).arg(color.name().mid(1)).arg(scale));
  if (!document()->resource(QTextDocument::ImageResource, key).isValid()) {
    QImage image(qCeil(size * scale), qCeil(size * scale), QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(scale);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.translate(size / 2.0, size / 2.0);
    painter.setPen(QPen(color, 1.25, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    if (icon == ReplyIcon::Copy) {
      painter.drawRoundedRect(QRectF(-2.5, -2.5, 8, 8), 1.4, 1.4);
      painter.drawPolyline(QPolygonF{{-5.5, 2.5}, {-5.5, -5.5}, {2.5, -5.5}});
    } else if (icon == ReplyIcon::Regenerate) {
      painter.drawArc(QRectF(-5, -5, 10, 10), 48 * 16, 285 * 16);
      painter.drawPolyline(QPolygonF{{5, -4.5}, {5, -0.5}, {1, -0.5}});
    } else {
      const qreal tip = icon == ReplyIcon::Previous ? -2.5 : 2.5;
      painter.drawPolyline(QPolygonF{{-tip, -4}, {tip, 0}, {-tip, 4}});
    }
    painter.end();
    document()->addResource(QTextDocument::ImageResource, key, image);
  }
  QTextImageFormat image;
  image.merge(action);
  image.setName(key.toString());
  image.setWidth(size);
  image.setHeight(size);
  image.setVerticalAlignment(QTextCharFormat::AlignMiddle);
  cursor.insertImage(image);
}

qreal ChatTranscript::bubbleWidth(qreal preferredWidth) const
{
  const qreal available = viewport()->width() - 2 * document()->documentMargin();
  // A fixed table width includes its right margin, which sits outside the painted bubble.
  return qMin(preferredWidth, qMax(2 * kBubbleHorizontalPadding + 1, available * 0.82)) +
         document()->documentMargin();
}

int ChatTranscript::insertUserMessage(QTextCursor& cursor, const QString& text, const QTextCharFormat& prose)
{
  const QFontMetricsF metrics(document()->defaultFont(), viewport());
  qreal textWidth = 0;
  for (const auto& line : text.split('\n')) textWidth = qMax(textWidth, metrics.horizontalAdvance(line));
  const qreal preferredWidth = qCeil(textWidth + 2 * kBubbleHorizontalPadding + 1);

  QTextTableFormat table;
  table.setProperty(kBubbleWidth, preferredWidth);
  table.setAlignment(Qt::AlignRight);
  table.setBorder(0);
  table.setCellSpacing(0);
  table.setCellPadding(0);
  table.setRightMargin(document()->documentMargin());
  table.setTopMargin(document()->isEmpty() ? 0 : kMessageGap);
  table.setWidth(QTextLength(QTextLength::FixedLength, bubbleWidth(preferredWidth)));
  auto cell = cursor.insertTable(1, 1, table)->cellAt(0, 0);
  QTextTableCellFormat padding;
  padding.setTopPadding(kBubbleVerticalPadding);
  padding.setBottomPadding(kBubbleVerticalPadding);
  padding.setLeftPadding(kBubbleHorizontalPadding);
  padding.setRightPadding(kBubbleHorizontalPadding);
  cell.setFormat(padding);

  auto body = cell.firstCursorPosition();
  QTextBlockFormat line;
  line.setLineHeight(24.4, QTextBlockFormat::MinimumHeight);
  body.setBlockFormat(line);
  body.insertText(text, prose);
  return cell.firstPosition();
}

void ChatTranscript::setTurnAnchor(int questionPosition, bool align)
{
  turnAnchor_ = questionPosition;
  auto* scroll = verticalScrollBar();
  const int previousScroll = scroll->value();
  const qreal margin = document()->documentMargin();
  auto* frame = document()->rootFrame();
  auto frameFormat = frame->frameFormat();
  qreal bottom = margin;
  int target = previousScroll;
  const auto question = questionPosition >= 0 ? document()->findBlock(questionPosition) : QTextBlock{};
  if (question.isValid()) {
    auto* layout = document()->documentLayout();
    // Resolve lazy frame positions before measuring a question inside its bubble.
    layout->documentSize();
    const qreal top = layout->blockBoundingRect(question).top() - kBubbleVerticalPadding;
    const qreal contentEnd = layout->blockBoundingRect(document()->lastBlock()).bottom();
    // Reserve a viewport for this turn. The spacer shrinks as the answer grows.
    if (top <= contentEnd) {
      bottom = qMax(margin, viewport()->height() - (contentEnd - top) - margin);
      if (align) target = qMax(0, qRound(top - margin));
    }
  }
  if (!qFuzzyCompare(frameFormat.bottomMargin(), bottom)) {
    frameFormat.setBottomMargin(bottom);
    frame->setFrameFormat(frameFormat);
  }
  scroll->setValue(target);
}

void ChatTranscript::insertAssistantMarkdown(QTextCursor& cursor, const QString& text, const QString& messageKey)
{
  if (hasRichMarkup(text)) {
    const auto& theme = chatTheme(window()->property("darkTheme").toBool());
    const auto* result = renderer_->render(text, QColor(theme.text), mathPixels());
    if (insertRichMarkdown(cursor, result, messageKey, historyMarkdown_)) return;
  }
  insertNativeMarkdown(cursor, text, historyMarkdown_);
}

void ChatTranscript::insertNativeMarkdown(QTextCursor& cursor, const QString& text, MarkdownResources& resources)
{
  QTextDocument markdown;
  markdown.setDefaultFont(document()->defaultFont());
  const QTextDocument::MarkdownFeatures features{QTextDocument::MarkdownDialectGitHub,
                                                QTextDocument::MarkdownNoHTML};
  markdown.setMarkdown(text, features);
  stripInternalLinks(markdown);
  QTextCharFormat codeFont;
  codeFont.setFontPointSize(12.5 * 72 / viewport()->logicalDpiY());
  struct CodeGroup {
    QTextBlock first;
    QString language;
    QStringList lines;
  };
  QList<CodeGroup> groups;
  QTextBlockFormat previous;
  for (auto block = markdown.begin(); block.isValid(); block = block.next()) {
    auto format = block.blockFormat();
    QTextCursor line(block);
    if (format.hasProperty(QTextFormat::BlockCodeLanguage)) {
      const bool first = !sameCodeRun(format, previous);
      if (first) groups.append({block, format.stringProperty(QTextFormat::BlockCodeLanguage), {}});
      groups.back().lines.append(block.text());
      const auto next = block.next();
      const bool last = !next.isValid() || !sameCodeRun(format, next.blockFormat());
      format.setProperty(kCodeEdges, last ? kCodeEnd : 0);
      format.setLeftMargin(format.leftMargin() + kCodeHorizontalPadding);
      format.setRightMargin(format.rightMargin() + kCodeHorizontalPadding);
      format.setTopMargin(0);
      format.setBottomMargin(last ? kCodeMargin + kCodeVerticalPadding : 0);
      format.setNonBreakableLines(false);
      format.setLineHeight(20, QTextBlockFormat::FixedHeight);
      line.mergeBlockCharFormat(codeFont);
      line.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
      line.mergeCharFormat(codeFont);
    } else if (!format.headingLevel()) {
      format.setLineHeight(24.4, QTextBlockFormat::MinimumHeight);
    }
    previous = format;
    line.clearSelection();
    line.setBlockFormat(format);
  }
  const auto& theme = chatTheme(window()->property("darkTheme").toBool());
  for (auto group = groups.crbegin(); group != groups.crend(); ++group) {
    const auto id = resources.rememberCode(group->lines.join('\n'));

    QTextCursor header(&markdown);
    header.setPosition(group->first.position());
    auto headerBlock = header.blockFormat();
    headerBlock.setProperty(kCodeEdges, kCodeStart);
    headerBlock.clearProperty(QTextFormat::BlockCodeLanguage);
    headerBlock.clearProperty(QTextFormat::BlockCodeFence);
    headerBlock.setTopMargin(kCodeMargin + kCodeVerticalPadding);
    headerBlock.setBottomMargin(5);
    header.setBlockFormat(headerBlock);
    QTextCharFormat label;
    label.setFontPointSize(9);
    label.setForeground(QColor(theme.muted));
    header.insertText(group->language.isEmpty() ? QObject::tr("代码") : group->language, label);
    header.insertText(QStringLiteral("   "), label);
    auto copy = label;
    copy.setForeground(QColor(theme.secondary));
    copy.setAnchor(true);
    copy.setAnchorHref("chat-code:" + id);
    copy.setToolTip(QObject::tr("复制代码"));
    header.insertText(QObject::tr("复制"), copy);

    // Inserting the break at the end of the header keeps the original code text in its own block.
    auto codeBlock = headerBlock;
    codeBlock.setProperty(kCodeEdges, group->lines.size() == 1 ? kCodeEnd : 0);
    codeBlock.setProperty(QTextFormat::BlockCodeLanguage, group->language);
    codeBlock.setTopMargin(0);
    codeBlock.setBottomMargin(group->lines.size() == 1 ? kCodeMargin + kCodeVerticalPadding : 0);
    header.insertBlock(codeBlock, QTextCharFormat{});
  }
  cursor.insertFragment(QTextDocumentFragment(&markdown));
}

bool ChatTranscript::viewportEvent(QEvent* event)
{
  const bool handled = QTextBrowser::viewportEvent(event);
  if (event->type() == QEvent::Resize) {
    QTimer::singleShot(0, this, [this] {
      resizeBubbles();
      resizeRichImages();
      if (turnAnchor_ >= 0) setTurnAnchor(turnAnchor_);
      schedulePreviewLayout();
    });
  }
  return handled;
}

void ChatTranscript::resizeBubbles()
{
  for (auto* frame : document()->rootFrame()->childFrames()) {
    auto format = frame->frameFormat();
    if (!format.hasProperty(kBubbleWidth)) continue;
    const auto width = bubbleWidth(format.doubleProperty(kBubbleWidth));
    if (qFuzzyCompare(format.width().rawValue(), width)) continue;
    format.setWidth(QTextLength(QTextLength::FixedLength, width));
    frame->setFrameFormat(format);
  }
}

void ChatTranscript::paintEvent(QPaintEvent* event)
{
  const qreal x = isRightToLeft() ? horizontalScrollBar()->maximum() - horizontalScrollBar()->value()
                                 : horizontalScrollBar()->value();
  const QPointF offset(x, verticalScrollBar()->value());
  const QRectF clip = QRectF(event->rect()).translated(offset);
  const auto& theme = chatTheme(window()->property("darkTheme").toBool());
  auto* layout = document()->documentLayout();

  // Draw the surfaces under Qt's text and selection rendering.
  {
    QPainter painter(viewport());
    painter.setRenderHint(QPainter::Antialiasing);
    painter.translate(-offset);
    painter.setClipRect(clip);
    painter.setPen(Qt::NoPen);
    for (auto* frame : document()->rootFrame()->childFrames()) {
      if (!frame->frameFormat().hasProperty(kBubbleWidth)) continue;
      const auto start = layout->blockBoundingRect(frame->firstCursorPosition().block());
      const auto finish = layout->blockBoundingRect(frame->lastCursorPosition().block());
      QRectF rect(start.topLeft(), QPointF(start.right(), finish.bottom()));
      rect.adjust(-kBubbleHorizontalPadding, -kBubbleVerticalPadding, kBubbleHorizontalPadding, kBubbleVerticalPadding);
      if (rect.intersects(clip)) painter.fillPath(bubbleShape(rect), QColor(theme.bubble));
    }

    // Start at the block before the damaged region so its lower padding can be painted.
    auto block = cursorForPosition(event->rect().topLeft()).block();
    if (block.previous().isValid()) block = block.previous();
    while (block.previous().isValid() && block.blockFormat().hasProperty(kCodeEdges) &&
           !(block.blockFormat().intProperty(kCodeEdges) & kCodeStart)) block = block.previous();
    painter.setPen(QPen(QColor(theme.border), 1));
    painter.setBrush(QColor(theme.code));
    for (; block.isValid(); block = block.next()) {
      const auto start = layout->blockBoundingRect(block);
      if (start.top() - kCodeVerticalPadding > clip.bottom()) break;
      if (!(block.blockFormat().intProperty(kCodeEdges) & kCodeStart)) continue;
      auto last = block;
      while (last.next().isValid() && !(last.blockFormat().intProperty(kCodeEdges) & kCodeEnd) &&
             last.next().blockFormat().hasProperty(kCodeEdges)) last = last.next();
      const auto layoutLine = block.layout()->lineAt(0);
      const qreal inset = layoutLine.isValid() ? layoutLine.x() : 0;
      const auto finish = layout->blockBoundingRect(last);
      QRectF rect(start.left() + inset, start.top(), start.width(), finish.bottom() - start.top());
      rect.adjust(-kCodeHorizontalPadding, -kCodeVerticalPadding, kCodeHorizontalPadding, kCodeVerticalPadding);
      if (rect.intersects(clip)) painter.drawRoundedRect(rect.adjusted(0.5, 0.5, -0.5, -0.5), 10, 10);
      block = last;
    }
  }
  QTextBrowser::paintEvent(event);
}
