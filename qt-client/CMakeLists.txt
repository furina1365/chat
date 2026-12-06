cmake_minimum_required(VERSION 3.23)
project(chat_qt_client LANGUAGES CXX)

find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets Network WebEngineWidgets)

add_executable(chat-qt
  main.cc
  AccountDialog.cc
  AccountMenu.cc
  ChatApi.cc
  ChatRenderer.cc
  ChatTheme.cc
  ChatTranscript.cc
  ChatTranscriptLive.cc
  ChatTranscriptReasoning.cc
  ChatTranscriptRich.cc
  ChatWindow.cc
  ChatWindowHistory.cc
  ChatWindowReply.cc
  ChatWindowUi.cc
  ClientConfig.cc
  ConversationList.cc
  ModelPicker.cc
  ReasoningPane.cc
  SseReader.cc
)
qt_add_resources(chat-qt "chat_resources" PREFIX "/" FILES ChatTheme.qss chat-qt.png)
set(chat_vendor "${CMAKE_CURRENT_SOURCE_DIR}/../frontend/vendor")
file(GLOB chat_math_fonts CONFIGURE_DEPENDS "${chat_vendor}/fonts/*.woff2")
qt_add_resources(chat-qt "chat_render" PREFIX "/chat-render" BASE render FILES render/raster.html render/raster.js)
qt_add_resources(chat-qt "chat_render_vendor" PREFIX "/chat-render/vendor" BASE "${chat_vendor}"
  FILES "${chat_vendor}/markdown.js" "${chat_vendor}/katex.css" "${chat_vendor}/THIRD-PARTY-NOTICES.txt" ${chat_math_fonts})
target_compile_features(chat-qt PRIVATE cxx_std_17)
target_link_libraries(chat-qt PRIVATE Qt6::Widgets Qt6::Network Qt6::WebEngineWidgets)
set_target_properties(chat-qt PROPERTIES AUTOMOC TRUE WIN32_EXECUTABLE TRUE MACOSX_BUNDLE TRUE)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  include(GNUInstallDirs)
  set(chat_icon_theme_dir "${CMAKE_INSTALL_DATADIR}/icons/hicolor")
  install(TARGETS chat-qt RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  install(FILES chat-qt.desktop DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
  install(FILES chat-qt.png DESTINATION "${chat_icon_theme_dir}/256x256/apps")
  set(chat_doc_dir "${CMAKE_INSTALL_DATADIR}/doc/chat-qt")
  install(FILES ../LICENSE DESTINATION "${chat_doc_dir}" RENAME copyright)
  install(FILES "${chat_vendor}/THIRD-PARTY-NOTICES.txt" DESTINATION "${chat_doc_dir}")
  # Icon theme lookups use the theme directory's timestamp to invalidate caches.
  install(CODE "
    set(chat_icon_theme_dir \"${chat_icon_theme_dir}\")
    cmake_path(ABSOLUTE_PATH chat_icon_theme_dir BASE_DIRECTORY \"\${CMAKE_INSTALL_PREFIX}\")
    file(TOUCH_NOCREATE \"\$ENV{DESTDIR}\${chat_icon_theme_dir}\")
  ")

  set(CPACK_GENERATOR DEB)
  set(CPACK_PACKAGE_NAME chat-qt)
  set(CPACK_PACKAGE_VERSION 0.0.0)
  set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Chat Qt desktop client")
  set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
  set(CPACK_DEBIAN_PACKAGE_MAINTAINER "furina1365")
  set(CPACK_DEBIAN_PACKAGE_SECTION net)
  set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
  include(CPack)
endif()
