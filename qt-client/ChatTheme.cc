#include "ChatTheme.hpp"

#include <QFile>

#include <utility>

const ChatTheme& chatTheme(bool dark)
{
  // The desktop client uses the light and dark tokens from frontend/src/styles.css.
  static const ChatTheme light{
      "#ffffff", "#f7f7f8", "#ffffff", "#f4f4f5",
      "#ebebee", "#e4e4e7", "#e4e4e7", "#d4d4d8",
      "#18181b", "#52525b", "#71717a", "#a1a1aa",
      "#18181b", "#27272a", "#ffffff",
      "#f2f2f4", "#f8f8fa", "#dce5f7", "#b91c1c",
  };
  static const ChatTheme night{
      "#0f1012", "#141518", "#18191d", "#1f2025",
      "#27282e", "#2e3038", "#2d2e33", "#404148",
      "#f4f4f5", "#a1a1aa", "#8e9099", "#70717a",
      "#f4f4f5", "#e4e4e7", "#111113",
      "#23242a", "#16171b", "#343d57", "#f87171",
  };
  return dark ? night : light;
}

QPalette ChatTheme::palette() const
{
  QPalette result;
  result.setColor(QPalette::Window, QColor(background));
  result.setColor(QPalette::WindowText, QColor(text));
  result.setColor(QPalette::Base, QColor(surface));
  result.setColor(QPalette::AlternateBase, QColor(hover));
  result.setColor(QPalette::Text, QColor(text));
  result.setColor(QPalette::ButtonText, QColor(secondary));
  result.setColor(QPalette::PlaceholderText, QColor(muted));
  result.setColor(QPalette::Highlight, QColor(selection));
  result.setColor(QPalette::HighlightedText, QColor(text));
  result.setColor(QPalette::Link, QColor(secondary));
  return result;
}

QString ChatTheme::styleSheet() const
{
  QFile file(":/ChatTheme.qss");
  if (!file.open(QIODevice::ReadOnly)) return {};
  auto style = QString::fromUtf8(file.readAll());
  const std::pair<const char*, const char*> tokens[]{
      {"@background@", background}, {"@sidebar@", sidebar}, {"@surface@", surface}, {"@subtle@", subtle},
      {"@hover@", hover}, {"@border@", border}, {"@strongBorder@", strongBorder},
      {"@text@", text}, {"@secondary@", secondary}, {"@muted@", muted}, {"@disabled@", disabled},
      {"@accent@", accent}, {"@accentHover@", accentHover}, {"@accentText@", accentText},
      {"@selection@", selection}, {"@error@", error},
  };
  for (const auto& [name, color] : tokens) style.replace(name, color);
  return style;
}
