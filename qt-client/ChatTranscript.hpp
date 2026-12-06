#pragma once

#include <QHash>
#include <QSet>
#include <QTextBrowser>
#include <optional>

class ChatRenderer;
class QJsonObject;
class QTimer;
class QWebEngineView;
class ReasoningPane;

class ChatTranscript : public QTextBrowser {
  Q_OBJECT

public:
  enum class ReplyIcon { Copy, Regenerate, Previous, Next };

  explicit ChatTranscript(QWidget* parent = nullptr);
  ~ChatTranscript() override;

  void insertReplyIcon(QTextCursor& cursor, ReplyIcon icon, const QTextCharFormat& action);
  int insertUserMessage(QTextCursor& cursor, const QString& text, const QTextCharFormat& prose);
  void setTurnAnchor(int questionPosition, bool align = false);
  void clear();
  bool copyCode(const QString& id) const;
  void insertAssistantMarkdown(QTextCursor& cursor, const QString& text, const QString& messageKey = {});
  void toggleArtifact(const QString& id);
  void resetRendering();
  void insertReasoning(QTextCursor& cursor, const QString& id, const QString& heading, const QString& text,
                       bool expanded, bool live);
  void appendReasoningDelta(const QString& id, const QString& text);
  void beginLiveMarkdown(QTextCursor& cursor, const QString& text, const QString& messageKey);
  void appendLiveMarkdown(const QString& text);
  void setLiveFollow(bool follow);

signals:
  void richChanged();
  void reasoningToggled(const QString& id);

protected:
  void paintEvent(QPaintEvent* event) override;
  bool viewportEvent(QEvent* event) override;

private:
  qreal bubbleWidth(qreal preferredWidth) const;
  void resizeBubbles();
  void resizeRichImages();
  void schedulePreviewLayout();
  void layoutPreviews();
  struct MarkdownResources {
    QString codePrefix;
    QHash<QString, QString> codeCopies;
    QHash<QString, QString> previewSources;
    QSet<QString> knownPreviews;
    QSet<QUrl> images;

    QString rememberCode(const QString& source);
  };

  void insertNativeMarkdown(QTextCursor& cursor, const QString& text, MarkdownResources& resources);
  bool insertRichMarkdown(QTextCursor& cursor, const QJsonObject* result, const QString& messageKey,
                          MarkdownResources& resources);
  static bool hasRichMarkup(const QString& text);
  int mathPixels() const;
  QString htmlSource(const QString& id) const;
  void clearMarkdownResources(MarkdownResources& resources);
  void scheduleLiveMarkdown();
  void refreshLiveMarkdown(bool submit);
  void paintLiveMarkdown(const QString& source, const QJsonObject* result);
  void clearReasoningLayout();
  void layoutReasoning();
  void removeReasoningPanes();

  struct ReasoningView {
    ReasoningPane* pane = nullptr;
    QTextCursor slot;
  };

  struct LiveMarkdown {
    QTextCursor start;
    QTextBlockFormat block;
    QTextCharFormat prose;
    QString key;
    QString source;
    QString painted;
    bool wantsMarkdown = false;
    bool rich = false;
    bool paintedRich = false;
  };

  ChatRenderer* renderer_;
  QTimer* liveMarkdownTimer_;
  MarkdownResources historyMarkdown_;
  MarkdownResources liveResources_;
  LiveMarkdown liveMarkdown_;
  std::optional<bool> liveFollow_;
  QHash<QString, QWebEngineView*> previewWidgets_;
  QSet<QString> expandedArtifacts_;
  QHash<QString, ReasoningView> reasoningViews_;
  bool previewLayoutScheduled_ = false;
  int turnAnchor_ = -1;

};
