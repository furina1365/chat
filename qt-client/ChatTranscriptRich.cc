#include "ChatTranscript.hpp"

#include "ChatRenderer.hpp"
#include "ChatTheme.hpp"
#include "ChatTranscriptFormat.hpp"

#include <QAbstractTextDocumentLayout>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QTimer>
#include <QWebEngineView>
#include <QtMath>

using namespace transcriptFormat;

namespace {

constexpr int kPreviewHeight = 460;


QColor syntaxColor(const QString& role, bool dark, const ChatTheme& theme)
{
  if (role == "comment") return QColor(dark ? "#7c828d" : "#6b7280");
  if (role == "keyword") return QColor(dark ? "#c084fc" : "#7c3aed");
  if (role == "string") return QColor(dark ? "#86efac" : "#15803d");
  if (role == "number") return QColor(dark ? "#fdba74" : "#c2410c");
  if (role == "symbol") return QColor(dark ? "#93c5fd" : "#1d4ed8");
  if (role == "type") return QColor(dark ? "#fde047" : "#a16207");
  return QColor(theme.text);
}

void action(QTextCursor& cursor, const QTextCharFormat& base, const QString& href, const QString& label,
            const QString& tooltip)
{
  auto format = base;
  format.setAnchor(true);
  format.setAnchorHref(href);
  format.setToolTip(tooltip);
  cursor.insertText(label, format);
}

void insertCode(QTextCursor& cursor, const QJsonObject& part, QTextBlockFormat block, bool dark, int dpi)
{
  auto runs = part.value("runs").toArray();
  const auto source = part.value("source").toString();
  if (runs.isEmpty()) runs.append(QJsonArray{source, ""});

  QTextCharFormat code;
  code.setFontFamilies({QStringLiteral("monospace")});
  code.setFontPointSize(12.5 * 72 / dpi);
  block.setLineHeight(20, QTextBlockFormat::FixedHeight);
  block.setTopMargin(0);
  block.setBottomMargin(0);
  block.setProperty(kCodeEdges, 0);
  cursor.insertBlock(block, code);

  qsizetype remaining = source.size() - (source.endsWith('\n') ? 1 : 0);
  const auto& theme = chatTheme(dark);
  for (const auto& run : runs) {
    const auto pair = run.toArray();
    const auto text = pair.at(0).toString().left(remaining);
    auto format = code;
    format.setForeground(syntaxColor(pair.at(1).toString(), dark, theme));
    qsizetype from = 0;
    for (qsizetype end = text.indexOf('\n'); end >= 0; end = text.indexOf('\n', from)) {
      cursor.insertText(text.mid(from, end - from), format);
      cursor.insertBlock(block, code);
      from = end + 1;
    }
    cursor.insertText(text.mid(from), format);
    remaining -= text.size();
    if (remaining <= 0) break;
  }
  block.setBottomMargin(kCodeMargin + kCodeVerticalPadding);
  block.setProperty(kCodeEdges, kCodeEnd);
  cursor.setBlockFormat(block);
}

void fitImage(QTextImageFormat& image, qreal width)
{
  const qreal originalWidth = image.property(kNaturalWidth).toDouble();
  const qreal originalHeight = image.property(kNaturalHeight).toDouble();
  const qreal fit = image.hasProperty(kHtmlSlot) ? width : qMin(originalWidth, width);
  image.setWidth(fit);
  image.setHeight(image.hasProperty(kHtmlSlot) ? originalHeight : originalHeight * fit / originalWidth);
}

}  // namespace

ChatTranscript::~ChatTranscript()
{
  removeReasoningPanes();
  qDeleteAll(previewWidgets_);
}

bool ChatTranscript::hasRichMarkup(const QString& text)
{
  return text.contains('$') || text.contains(QStringLiteral("\\(")) || text.contains(QStringLiteral("\\[")) ||
         text.contains(QStringLiteral("```")) || text.contains(QStringLiteral("~~~"));
}

int ChatTranscript::mathPixels() const
{
  return qBound(14, fontMetrics().height(), 24);
}

bool ChatTranscript::insertRichMarkdown(QTextCursor& cursor, const QJsonObject* result, const QString& messageKey,
                                        MarkdownResources& resources)
{
  if (!result || !result->contains("html")) return false;
  const bool dark = window()->property("darkTheme").toBool();
  const auto& theme = chatTheme(dark);
  QTextDocument markdown;
  markdown.setDefaultFont(document()->defaultFont());
  markdown.setDefaultStyleSheet(QStringLiteral("p,li { line-height: 150%; } blockquote { margin-left: 12px; }"));
  markdown.setHtml(result->value("html").toString());
  stripInternalLinks(markdown);
  const qreal available = qMax(80.0, viewport()->width() - 2 * document()->documentMargin() - 28);
  const auto insertImage = [&](QTextCursor& target, const QJsonObject& part, const QString& name, const QString& slot = {}) {
    const QUrl url("chat-rendered:" + resources.codePrefix + name);
    auto bitmap = QImage::fromData(QByteArray::fromBase64(part.value("png").toString().toLatin1()), "PNG");
    if (!slot.isEmpty()) {
      bitmap = QImage(1, 1, QImage::Format_ARGB32_Premultiplied);
      bitmap.fill(Qt::transparent);
    }
    if (bitmap.isNull()) return false;
    for (auto* doc : {document(), &markdown}) doc->addResource(QTextDocument::ImageResource, url, bitmap);
    resources.images.insert(url);
    QTextImageFormat format;
    format.setName(url.toString());
    format.setProperty(QTextFormat::ImageAltText, part.value("alt").toString(part.value("source").toString()));
    format.setProperty(kNaturalWidth, qMax(1, part.value("width").toInt()));
    format.setProperty(kNaturalHeight, !slot.isEmpty() ? qBound(120, qRound(window()->height() * 0.68), kPreviewHeight)
                                                      : qMax(1, part.value("height").toInt()));
    if (!slot.isEmpty()) format.setProperty(kHtmlSlot, slot);
    fitImage(format, available);
    format.setVerticalAlignment(QTextCharFormat::AlignMiddle);
    target.insertImage(format);
    return true;
  };

  int index = 0;
  for (const auto& item : result->value("parts").toArray()) {
    const auto part = item.toObject();
    const auto marker = part.value("marker").toString();
    QTextCursor target = markdown.find(marker);
    if (target.isNull()) continue;
    const auto kind = part.value("kind").toString();
    const auto source = part.value("source").toString();
    target.removeSelectedText();
    if (kind == "math") {
      const bool display = part.value("display").toBool();
      auto block = target.blockFormat();
      if (display) {
        block.setAlignment(Qt::AlignHCenter);
        block.setTopMargin(10);
        block.setBottomMargin(10);
        target.setBlockFormat(block);
      }
      if (!insertImage(target, part, marker)) target.insertText(source);
      continue;
    }

    const auto id = QString::fromLatin1(QCryptographicHash::hash(
        messageKey.toUtf8() + ':' + QByteArray::number(index++) + ':' + source.toUtf8(), QCryptographicHash::Sha256).toHex());
    const auto actionId = resources.rememberCode(source);
    const bool showSvg = kind == "svg";
    const bool showSvgSource = showSvg && expandedArtifacts_.contains(id);
    const bool showHtml = kind == "html" && expandedArtifacts_.contains(id);
    if (kind == "html") resources.knownPreviews.insert(id);
    auto block = target.blockFormat();
    block.setTopMargin(kCodeMargin + kCodeVerticalPadding);
    block.setBottomMargin(5);
    block.setLeftMargin(block.leftMargin() + kCodeHorizontalPadding);
    block.setRightMargin(block.rightMargin() + kCodeHorizontalPadding);
    block.setProperty(kCodeEdges, kCodeStart);
    target.setBlockFormat(block);
    QTextCharFormat toolbar;
    toolbar.setFontPointSize(9);
    toolbar.setForeground(QColor(theme.secondary));
    const auto language = part.value("language").toString();
    target.insertText((kind == "html" ? QStringLiteral("HTML") : kind == "svg" ? QStringLiteral("SVG") :
                       language.isEmpty() ? QStringLiteral("text") : language) + QStringLiteral("   "), toolbar);
    if (kind == "html" || kind == "svg") {
      const auto toggle = kind == "html" ? (showHtml ? tr("查看源码") : tr("预览"))
                                         : (showSvgSource ? tr("隐藏 SVG 源码") : tr("查看 SVG 源码"));
      action(target, toolbar, "chat-artifact:" + id, toggle, toggle);
      target.insertText(QStringLiteral("   "), toolbar);
    }
    const auto copy = kind == "html" ? tr("复制 HTML 源码") : kind == "svg" ? tr("复制 SVG 源码") : tr("复制代码");
    action(target, toolbar, "chat-code:" + actionId, tr("复制"), copy);
    if (showSvg || showHtml) {
      block.setTopMargin(0);
      block.setBottomMargin(showSvgSource ? 6 : kCodeMargin + kCodeVerticalPadding);
      block.setProperty(kCodeEdges, showSvgSource ? 0 : kCodeEnd);
      if (showSvg) block.setAlignment(Qt::AlignHCenter);
      target.insertBlock(block);
      if (showHtml) resources.previewSources.insert(id, part.value("html").toString());
      insertImage(target, part, marker, showHtml ? id : QString{});
      if (showSvgSource) {
        block.setAlignment(Qt::AlignLeft);
        insertCode(target, part, block, dark, viewport()->logicalDpiY());
      }
    } else {
      insertCode(target, part, block, dark, viewport()->logicalDpiY());
    }
  }

  cursor.insertFragment(QTextDocumentFragment(&markdown));
  if (!resources.previewSources.isEmpty()) schedulePreviewLayout();
  return true;
}

void ChatTranscript::toggleArtifact(const QString& id)
{
  if (!expandedArtifacts_.remove(id)) expandedArtifacts_.insert(id);
  emit richChanged();
  if (htmlSource(id).isEmpty()) return;
  for (auto block = document()->begin(); block.isValid(); block = block.next()) {
    for (auto it = block.begin(); !it.atEnd(); ++it) {
      const auto format = it.fragment().charFormat();
      if (format.stringProperty(kHtmlSlot) != id) continue;
      const auto bounds = document()->documentLayout()->blockBoundingRect(block);
      auto* scroll = verticalScrollBar();
      const int top = qRound(bounds.top()) - scroll->value();
      const int previewHeight = qRound(format.toImageFormat().height());
      if (top < 0 || top + previewHeight > viewport()->height()) {
        scroll->setValue(qRound(bounds.top()) - qMax(8, (viewport()->height() - previewHeight) / 2));
      }
      return;
    }
  }
}

QString ChatTranscript::htmlSource(const QString& id) const
{
  const auto source = liveResources_.previewSources.value(id);
  return source.isEmpty() ? historyMarkdown_.previewSources.value(id) : source;
}

void ChatTranscript::clearMarkdownResources(MarkdownResources& resources)
{
  resources.previewSources.clear();
  resources.knownPreviews.clear();
  resources.codeCopies.clear();
  for (const auto& url : resources.images) document()->addResource(QTextDocument::ImageResource, url, QVariant{});
  resources.images.clear();
  if (!previewWidgets_.isEmpty()) schedulePreviewLayout();
}

void ChatTranscript::resetRendering()
{
  renderer_->reset();
  removeReasoningPanes();
  expandedArtifacts_.clear();
  qDeleteAll(previewWidgets_);
  previewWidgets_.clear();
}

void ChatTranscript::resizeRichImages()
{
  if (historyMarkdown_.images.isEmpty() && liveResources_.images.isEmpty()) return;
  const qreal available = qMax(80.0, viewport()->width() - 2 * document()->documentMargin() - 28);
  struct Resize {
    int position;
    int length;
    QTextImageFormat format;
  };
  QList<Resize> changes;
  for (auto block = document()->begin(); block.isValid(); block = block.next()) {
    for (auto it = block.begin(); !it.atEnd(); ++it) {
      const auto fragment = it.fragment();
      auto format = fragment.charFormat().toImageFormat();
      if (!format.hasProperty(kNaturalWidth)) continue;
      const QSizeF previous(format.width(), format.height());
      if (format.hasProperty(kHtmlSlot)) {
        format.setProperty(kNaturalHeight, qBound(120, qRound(window()->height() * 0.68), kPreviewHeight));
      }
      fitImage(format, available);
      if (previous != QSizeF(format.width(), format.height())) {
        changes.append({fragment.position(), fragment.length(), format});
      }
    }
  }
  QTextCursor cursor(document());
  cursor.beginEditBlock();
  for (const auto& change : changes) {
    cursor.setPosition(change.position);
    cursor.setPosition(change.position + change.length, QTextCursor::KeepAnchor);
    cursor.setCharFormat(change.format);
  }
  cursor.endEditBlock();
}

void ChatTranscript::schedulePreviewLayout()
{
  const bool pendingPreview = !historyMarkdown_.previewSources.isEmpty() || !liveResources_.previewSources.isEmpty();
  if (previewLayoutScheduled_ || (!pendingPreview && previewWidgets_.isEmpty() && reasoningViews_.isEmpty())) return;
  previewLayoutScheduled_ = true;
  QTimer::singleShot(0, this, &ChatTranscript::layoutPreviews);
}

void ChatTranscript::layoutPreviews()
{
  previewLayoutScheduled_ = false;
  layoutReasoning();
  QSet<QString> visible;
  if (!historyMarkdown_.previewSources.isEmpty() || !liveResources_.previewSources.isEmpty()) {
    auto* layout = document()->documentLayout();
    for (auto block = document()->begin(); block.isValid(); block = block.next()) {
      const auto bounds = layout->blockBoundingRect(block).translated(0, -verticalScrollBar()->value());
      if (bounds.bottom() <= 0 || bounds.top() >= viewport()->height()) continue;
      for (auto it = block.begin(); !it.atEnd(); ++it) {
        const auto fragment = it.fragment();
        const auto format = fragment.charFormat().toImageFormat();
        const auto id = format.stringProperty(kHtmlSlot);
        if (id.isEmpty()) continue;
        const auto source = htmlSource(id);
        if (source.isEmpty()) continue;
        QTextCursor position(document());
        position.setPosition(fragment.position());
        const QRect rectangle(cursorRect(position).x(), qRound(bounds.top()),
                              qRound(format.width()), qRound(format.height()));
        if (!viewport()->rect().intersects(rectangle)) continue;
        visible.insert(id);
        auto*& view = previewWidgets_[id];
        if (!view) view = renderer_->previewHtml(source, viewport());
        view->setGeometry(rectangle);
        view->show();
      }
    }
  }
  for (auto it = previewWidgets_.begin(); it != previewWidgets_.end();) {
    if (!historyMarkdown_.knownPreviews.contains(it.key()) && !liveResources_.knownPreviews.contains(it.key())) {
      delete it.value();
      it = previewWidgets_.erase(it);
    } else {
      if (!visible.contains(it.key())) it.value()->hide();
      ++it;
    }
  }
}
