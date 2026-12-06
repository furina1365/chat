#pragma once

#include <QTextFormat>

class QTextDocument;

namespace transcriptFormat {
void stripInternalLinks(QTextDocument& markdown);

constexpr int kCodeEdges = QTextFormat::UserProperty + 2;
constexpr int kCodeStart = 1;
constexpr int kCodeEnd = 2;
constexpr int kNaturalWidth = QTextFormat::UserProperty + 3;
constexpr int kNaturalHeight = QTextFormat::UserProperty + 4;
constexpr int kHtmlSlot = QTextFormat::UserProperty + 5;
constexpr qreal kCodeHorizontalPadding = 14;
constexpr qreal kCodeVerticalPadding = 12;
constexpr qreal kCodeMargin = 12;
}  // namespace transcriptFormat
