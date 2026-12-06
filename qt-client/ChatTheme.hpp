#pragma once

#include <QPalette>
#include <QString>

struct ChatTheme {
  const char* background;
  const char* sidebar;
  const char* surface;
  const char* subtle;
  const char* hover;
  const char* active;
  const char* border;
  const char* strongBorder;
  const char* text;
  const char* secondary;
  const char* muted;
  const char* disabled;
  const char* accent;
  const char* accentHover;
  const char* accentText;
  const char* bubble;
  const char* code;
  const char* selection;
  const char* error;

  QPalette palette() const;
  QString styleSheet() const;
};

const ChatTheme& chatTheme(bool dark);
