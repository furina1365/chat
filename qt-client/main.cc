#include "WebChatWindow.hpp"

#include <QApplication>
#include <QCommandLineParser>
#include <QIcon>

int main(int argc, char* argv[])
{
  QApplication app(argc, argv);
  app.setOrganizationName("furina1365");
  app.setApplicationName("Chat Qt");
  app.setDesktopFileName("chat-qt");
  app.setWindowIcon(QIcon(":/chat-qt.png"));
  QCommandLineParser parser;
  parser.addHelpOption();
  const QCommandLineOption configOption("config", "Read the client configuration from this JSON file.", "path");
  parser.addOption(configOption);
  parser.process(app);

  WebChatWindow window(ClientConfig::load(parser.value(configOption)));
  window.show();
  return app.exec();
}
