cmake_minimum_required(VERSION 3.23)
project(chat_qt_client LANGUAGES CXX)

find_package(Qt6 6.4 REQUIRED COMPONENTS Widgets Network WebEngineWidgets)
option(CHAT_QT_BUILD_TESTS "Build the Qt client tests" OFF)

add_library(chat-qt-shell OBJECT ClientConfig.cc WebChatWindow.cc)
qt_add_resources(chat-qt-shell "chat_resources" PREFIX "/" FILES chat-qt.png)
target_compile_features(chat-qt-shell PUBLIC cxx_std_17)
target_include_directories(chat-qt-shell PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(chat-qt-shell PUBLIC Qt6::Widgets Qt6::WebEngineWidgets)
set_target_properties(chat-qt-shell PROPERTIES AUTOMOC TRUE)

add_executable(chat-qt main.cc)
target_link_libraries(chat-qt PRIVATE chat-qt-shell)
set_target_properties(chat-qt PROPERTIES WIN32_EXECUTABLE TRUE MACOSX_BUNDLE TRUE)

if(CHAT_QT_BUILD_TESTS)
  find_package(Qt6 6.4 REQUIRED COMPONENTS Test)
  enable_testing()
  set(CHAT_QT_TEST_SERVER "" CACHE FILEPATH "Chat server executable for the live desktop integration test")

  # The pre-migration Widgets implementation is kept only for its existing regression suite.
  set(chat_vendor "${CMAKE_CURRENT_SOURCE_DIR}/../frontend/vendor")
  add_library(chat-qt-ui OBJECT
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
    ConversationList.cc
    ModelPicker.cc
    ReasoningPane.cc
    SseReader.cc
  )
  qt_add_resources(chat-qt-ui "widget_resources" PREFIX "/" FILES ChatTheme.qss)
  file(GLOB chat_math_fonts CONFIGURE_DEPENDS "${chat_vendor}/fonts/*.woff2")
  qt_add_resources(chat-qt-ui "chat_render" PREFIX "/chat-render" BASE render FILES render/raster.html render/raster.js)
  qt_add_resources(chat-qt-ui "chat_render_vendor" PREFIX "/chat-render/vendor" BASE "${chat_vendor}"
    FILES "${chat_vendor}/markdown.js" "${chat_vendor}/katex.css" "${chat_vendor}/THIRD-PARTY-NOTICES.txt" ${chat_math_fonts})
  target_compile_features(chat-qt-ui PUBLIC cxx_std_17)
  target_include_directories(chat-qt-ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(chat-qt-ui PUBLIC Qt6::Widgets Qt6::Network Qt6::WebEngineWidgets)
  set_target_properties(chat-qt-ui PROPERTIES AUTOMOC TRUE)

  function(chat_qt_test_target target source)
    add_executable("${target}" "../tests/qt/${source}")
    target_link_libraries("${target}" PRIVATE chat-qt-shell Qt6::Test ${ARGN})
    set_target_properties("${target}" PROPERTIES AUTOMOC TRUE)
  endfunction()

  function(chat_qt_test name target)
    add_test(NAME "qt.${name}" COMMAND "${target}" ${ARGN})
    set_tests_properties("qt.${name}" PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" LABELS qt TIMEOUT 60)
  endfunction()

  chat_qt_test_target(chat-qt-window-tests chat_window_integration_test.cc chat-qt-ui)
  chat_qt_test_target(chat-qt-component-tests chat_components_qtest.cc chat-qt-ui)
  chat_qt_test_target(chat-qt-renderer-tests chat_renderer_qtest.cc chat-qt-ui)
  chat_qt_test_target(chat-qt-webengine-tests chat_webengine_qtest.cc)
  add_dependencies(chat-qt-webengine-tests chat-qt)
  target_compile_definitions(chat-qt-webengine-tests PRIVATE CHAT_QT_BUILT_EXECUTABLE="$<TARGET_FILE:chat-qt>")
  chat_qt_test(config chat-qt-component-tests
    validatesServerOrigin loadsExplicitClientConfig reportsMissingExplicitConfig recognizesEndedSessions)
  chat_qt_test(sse chat-qt-component-tests
    parsesEverySplitOfAUnicodeStream skipsCommentsAndWaitsForCompleteEvents readsLongStreamLinesInSmallChunks)
  chat_qt_test(widgets chat-qt-component-tests restoresSupportedModelChoices sortsHistoryByTimestampAndNumericId)
  chat_qt_test(transcript chat-qt-component-tests
    rendersMarkdownAndLeavesUserTextLiteral keepsTextOfNonWebLinksWithoutActivatingThem
    expandsLiveReasoningAndReopensTheSavedContent)
  chat_qt_test(chat_entry chat-qt-window-tests
    blocksLoginUntilConfigurationAllowsIt loadsModelsAndHistoryAfterLogin acceptsCorrectedPasswordAfterFailedLogin
    returnsToLoginAfterSessionEnds)
  chat_qt_test(chat_history chat-qt-window-tests
    opensHistoryWithItsRecordedModel keepsHistoryTitleUntilRenameSucceeds keepsDraftsAndRepliesWithTheirConversations
    paginatesHistoryAndDeduplicatesOverlap retriesAnUnavailableHistoryDetail deletingTheOpenConversationClearsItsDraft)
  chat_qt_test(chat_reply chat-qt-window-tests
    streamsFirstReplyAndReloadsItsSavedMessages stopsActiveReplyAndKeepsItsPartialContent
    retriesUnacceptedReplyWithTheSameRequest switchesBetweenSavedReplyVersions continuesReplyWithoutDuplicatingItsPrefix
    regeneratesUsingTheCurrentModelAndOriginalQuestion reloadsSavedReplyWhenTerminalEventIsMissing copiesTheSavedReplyFromItsAction)
  chat_qt_test(composer chat-qt-window-tests composerRespectsLineBreaksImeAndModelChoice composerEnforcesThePromptLimit)
  chat_qt_test(account chat-qt-window-tests
    showsUsageAndLogsOutFromTheAccountMenu changesUsernameInTheCurrentSession validatesPasswordConfirmationAndSignsOutAfterChangingIt
    verifiesPasswordAndBindsAnEmailWithItsCode revokesOnlyTheSelectedOtherDevice)
  chat_qt_test(appearance chat-qt-window-tests persistsThemeAfterReopeningTheWindow)
  chat_qt_test(renderer chat-qt-renderer-tests)
  chat_qt_test(webengine chat-qt-webengine-tests)
  set_tests_properties(qt.webengine PROPERTIES TIMEOUT 180)
  set(webengine_tests qt.webengine qt.renderer)
  if(CHAT_QT_TEST_SERVER)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    chat_qt_test_target(chat-qt-live-tests chat_live_qtest.cc)
    add_test(NAME qt.live
      COMMAND "${Python3_EXECUTABLE}" -m tests.qt.live_client
              --server "${CHAT_QT_TEST_SERVER}" --test "$<TARGET_FILE:chat-qt-live-tests>"
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set_tests_properties(qt.live PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" LABELS "qt;integration" TIMEOUT 180)
    list(APPEND webengine_tests qt.live)
  endif()
  set_tests_properties(${webengine_tests} PROPERTIES ENVIRONMENT_MODIFICATION
    "DISPLAY=unset:;WAYLAND_DISPLAY=unset:;QT_QUICK_BACKEND=set:software;QTWEBENGINE_CHROMIUM_FLAGS=string_append: --disable-gpu")
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  include(GNUInstallDirs)
  set(chat_icon_theme_dir "${CMAKE_INSTALL_DATADIR}/icons/hicolor")
  install(TARGETS chat-qt RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  install(FILES chat-qt.desktop DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
  install(FILES chat-qt.png DESTINATION "${chat_icon_theme_dir}/256x256/apps")
  set(chat_doc_dir "${CMAKE_INSTALL_DATADIR}/doc/chat-qt")
  install(FILES ../LICENSE DESTINATION "${chat_doc_dir}" RENAME copyright)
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
  # Plugins are loaded dynamically, and private SDK libraries can be unknown to dpkg-shlibdeps.
  set(CPACK_DEBIAN_PACKAGE_DEPENDS "qt6-qpa-plugins, libqt6webenginewidgets6")
  set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
  include(CPack)
endif()
