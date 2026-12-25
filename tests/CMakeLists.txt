find_package(GTest REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
include(GoogleTest)

function(chat_test_executable target)
  add_executable("${target}" ${ARGN})
  target_link_libraries("${target}" PRIVATE chat_backend GTest::gtest_main)
  target_include_directories("${target}" PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
endfunction()

file(GLOB_RECURSE CHAT_UNIT_SOURCES CONFIGURE_DEPENDS "*_test.cc")
list(FILTER CHAT_UNIT_SOURCES EXCLUDE REGEX "_integration_test\\.cc$")
chat_test_executable(chat_unit_tests ${CHAT_UNIT_SOURCES} support/curl_call_fault.cc support/allocation_fault.cc)
target_link_options(chat_unit_tests PRIVATE
  "LINKER:--wrap=curl_global_init" "LINKER:--wrap=curl_url" "LINKER:--wrap=curl_url_get"
  "LINKER:--wrap=curl_url_set"
  "LINKER:--wrap=curl_easy_init" "LINKER:--wrap=curl_easy_escape" "LINKER:--wrap=RAND_bytes"
  "LINKER:--wrap=curl_multi_add_handle" "LINKER:--wrap=curl_multi_perform"
  "LINKER:--wrap=curl_multi_poll" "LINKER:--wrap=curl_multi_info_read"
  "LINKER:--wrap=EVP_EncodeBlock" "LINKER:--wrap=connect"
  "LINKER:--wrap=getaddrinfo" "LINKER:--wrap=freeaddrinfo" "LINKER:--wrap=llhttp_execute"
  "LINKER:--wrap=mysql_server_init")
gtest_discover_tests(chat_unit_tests
  DISCOVERY_MODE POST_BUILD
  TEST_PREFIX unit.
  PROPERTIES LABELS unit TIMEOUT 30
)

function(chat_python_test name labels timeout module)
  add_test(NAME "${name}"
    COMMAND "${Python3_EXECUTABLE}" -m "${module}" ${ARGN}
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
  )
  set_tests_properties("${name}" PROPERTIES LABELS "${labels}" TIMEOUT "${timeout}")
endfunction()

chat_python_test(unit.architecture "unit" 15 tests.architecture)
chat_python_test(database.isolation "database" 210 tests.database.regression_databases)
chat_python_test(release.docker "release" 60 tests.release.docker_release -v)
chat_python_test(release.deploy "release" 60 tests.release.deploy_release -v)

chat_test_executable(chat_sse_idle_tests net/sse_idle_integration_test.cc)
chat_python_test(integration.net.sse_idle "integration;net" 160 tests.net.sse_idle_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_sse_idle_tests>")
chat_test_executable(chat_disconnect_tests net/disconnect_integration_test.cc)
chat_python_test(integration.net.disconnect "integration;net" 150 tests.net.disconnect_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_disconnect_tests>")
chat_test_executable(chat_connection_tests net/connection_integration_test.cc)
if(NET_BACKEND STREQUAL "proactor")
  target_link_options(chat_connection_tests PRIVATE "LINKER:--wrap=io_uring_submit")
endif()
gtest_discover_tests(chat_connection_tests
  DISCOVERY_MODE POST_BUILD
  TEST_PREFIX integration.net.
  PROPERTIES LABELS "integration\;net" TIMEOUT 15
)

chat_test_executable(chat_first_output_tests chat/first_stream_output_integration_test.cc)
chat_python_test(integration.chat.first_output "integration;chat" 150 tests.chat.first_stream_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_first_output_tests>")
chat_test_executable(chat_continue_reply_tests chat/continue_reply_integration_test.cc)
chat_python_test(integration.chat.continue_reply "integration;chat" 180 tests.chat.continue_reply_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_continue_reply_tests>")
chat_test_executable(chat_stream_limit_tests chat/stream_size_limits_integration_test.cc)
chat_python_test(integration.chat.stream_limits "integration;chat" 120 tests.chat.stream_size_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_stream_limit_tests>")
chat_test_executable(chat_model_restore_tests chat/model_restore_integration_test.cc)
chat_python_test(integration.chat.model_restore "integration;chat" 120 tests.chat.model_restore_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_model_restore_tests>")

chat_test_executable(chat_admin_turnstile_tests auth/admin_turnstile_integration_test.cc)
chat_python_test(integration.auth.admin_login "integration;auth" 120 tests.auth.admin_turnstile_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_admin_turnstile_tests>")
chat_test_executable(chat_user_login_turnstile_tests auth/user_login_turnstile_integration_test.cc)
chat_python_test(integration.auth.login "integration;auth" 120 tests.auth.user_login_turnstile_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_user_login_turnstile_tests>")
chat_test_executable(chat_registration_tests auth/registration_integration_test.cc)
chat_python_test(integration.auth.registration "integration;auth" 200 tests.auth.registration_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_registration_tests>")
chat_test_executable(chat_account_switch_tests auth/account_switch_integration_test.cc)
chat_python_test(integration.auth.account_switch "integration;auth" 150 tests.auth.account_switch_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_account_switch_tests>")
chat_test_executable(chat_credential_tests auth/chat_credential_integration_test.cc)
chat_python_test(integration.auth.credential "integration;auth" 210 tests.auth.chat_credential_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_credential_tests>")

chat_test_executable(chat_webhook_tests notify/webhook_notifications_integration_test.cc)
chat_python_test(integration.notify.webhook "integration;notify" 180 tests.notify.webhook_fixture
  --server "$<TARGET_FILE:server>" --backend "${NET_BACKEND}" "$<TARGET_FILE:chat_webhook_tests>")
chat_test_executable(chat_webhook_infra_tests notify/webhook_infra_integration_test.cc)
chat_python_test(integration.notify.infra "integration;notify" 210 tests.notify.infra_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_webhook_infra_tests>")
chat_test_executable(chat_webhook_summary_tests notify/webhook_summary_integration_test.cc)
chat_python_test(integration.notify.summary "integration;notify" 210 tests.notify.webhook_summary_fixture
  --server "$<TARGET_FILE:server>" --backend "${NET_BACKEND}" "$<TARGET_FILE:chat_webhook_summary_tests>")
chat_test_executable(chat_notify_chat_tests notify/webhook_chat_integration_test.cc)
chat_python_test(integration.notify.chat "integration;notify" 210 tests.notify.chat_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_notify_chat_tests>")
chat_python_test(integration.notify.chat_save_failure "integration;notify" 180 tests.notify.chat_fixture
  --server "$<TARGET_FILE:server>" --reply-save-failed "$<TARGET_FILE:chat_notify_chat_tests>")

chat_test_executable(chat_history_tests
  history/history_integration_test.cc
  database/storage_integration_test.cc
  quota/ledger_integration_test.cc
  support/allocation_fault.cc
)
target_link_options(chat_history_tests PRIVATE "LINKER:--wrap=mysql_thread_init" "LINKER:--wrap=mysql_real_query"
  "LINKER:--wrap=mysql_fetch_fields")
chat_python_test(integration.history.progress "integration;history;db" 150 tests.support.run_with_server
  --database-only "$<TARGET_FILE:chat_history_tests>" --gtest_filter=HistoryIntegration.*:StorageIntegration.*)
chat_test_executable(chat_mysql_idle_tests database/mysql_idle_integration_test.cc)
chat_python_test(integration.db.mysql_idle "integration;db" 180 tests.database.mysql_idle_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_mysql_idle_tests>")
chat_test_executable(chat_generation_lease_tests history/generation_lease_integration_test.cc)
chat_python_test(integration.history.generation_lease "integration;history" 200 tests.history.generation_lease_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_generation_lease_tests>")
chat_python_test(integration.quota.ledger "integration;quota" 150 tests.support.run_with_server
  --database-only "$<TARGET_FILE:chat_history_tests>" --gtest_filter=QuotaLedgerIntegration.*)

chat_test_executable(chat_quota_protocol_tests quota/protocols/quota_protocol_integration_test.cc)
foreach(protocol messages responses)
  chat_python_test("integration.quota.${protocol}" "integration;quota" 120 tests.quota.protocols.fixture
    --server "$<TARGET_FILE:server>" --protocol "${protocol}" "$<TARGET_FILE:chat_quota_protocol_tests>")
endforeach()
chat_test_executable(chat_personal_quota_tests quota/protocols/personal_quota_integration_test.cc)
chat_python_test(integration.quota.personal "integration;quota" 160 tests.quota.protocols.rolling_fixture
  --server "$<TARGET_FILE:server>" --scope personal "$<TARGET_FILE:chat_personal_quota_tests>")
chat_test_executable(chat_site_quota_tests quota/protocols/site_quota_integration_test.cc)
chat_python_test(integration.quota.site "integration;quota" 160 tests.quota.protocols.rolling_fixture
  --server "$<TARGET_FILE:server>" --scope site "$<TARGET_FILE:chat_site_quota_tests>")

chat_test_executable(chat_protocol_tests ai/upstream_protocol_integration_test.cc support/allocation_fault.cc)
gtest_discover_tests(chat_protocol_tests
  TEST_PREFIX integration.protocol.
  PROPERTIES LABELS "integration\;ai" TIMEOUT 30
    ENVIRONMENT "no_proxy=127.0.0.1\;NO_PROXY=127.0.0.1"
)
chat_test_executable(chat_siteverify_transport_tests auth/siteverify_transport_integration_test.cc support/allocation_fault.cc)
gtest_discover_tests(chat_siteverify_transport_tests
  TEST_PREFIX integration.auth.
  PROPERTIES LABELS "integration\;auth" TIMEOUT 15
    ENVIRONMENT "no_proxy=127.0.0.1\;NO_PROXY=127.0.0.1"
)
chat_test_executable(chat_notification_tests notify/notify_delivery_integration_test.cc)
gtest_discover_tests(chat_notification_tests
  TEST_PREFIX integration.delivery.
  PROPERTIES LABELS "integration\;notify" TIMEOUT 30
    ENVIRONMENT "no_proxy=127.0.0.1\;NO_PROXY=127.0.0.1"
)

chat_test_executable(chat_model_api_tests ai/service/model_api_integration_test.cc)
chat_python_test(integration.ai.context_limit "integration;ai" 150 tests.ai.service.fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_model_api_tests>"
  --gtest_filter=ModelApiTest.ContextErrorsPersistFailedTurnsAndReleaseGeneration:ModelApiTest.ShorterFollowupOmitsPreviouslyRejectedQuestion)
chat_python_test(integration.ai.thinking_effort "integration;ai" 150 tests.ai.service.fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_model_api_tests>"
  --gtest_filter=ModelApiTest.AdvertisesThinkingEffortOnlyForSupportedModelAndProtocolPairs:ModelApiTest.SendsDefaultAndExplicitThinkingEffortAndPreservesOtherModels:ModelApiTest.RejectsInvalidOrUnsupportedThinkingBeforePersistingOrCallingUpstream)

chat_test_executable(chat_http_tests
  http/http_integration_test.cc http/keepalive_integration_test.cc http/sse_framing_integration_test.cc)
chat_python_test(integration.http.transport "integration;http" 150 tests.support.run_with_server
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_http_tests>" --gtest_filter=HttpServer.*)
chat_python_test(integration.http.response_cancel "integration;http" 15 tests.support.gtest
  "$<TARGET_FILE:chat_http_tests>" --gtest_filter=HttpConnectionLifecycle.*)
chat_python_test(integration.http.sse_framing "integration;http" 30 tests.support.gtest
  "$<TARGET_FILE:chat_http_tests>" --gtest_filter=SseHttpFraming.*)
chat_python_test(integration.http.keepalive "integration;http" 120 tests.http.keepalive_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_http_tests>" "HttpKeepAlive.*")
chat_python_test(integration.http.keepalive_idle "integration;http" 120 tests.http.keepalive_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_http_tests>" "HttpKeepAliveIdle.*")

chat_test_executable(chat_startup_tests http/startup_integration_test.cc)
chat_python_test(integration.config.startup "integration;config" 150 tests.support.run_with_server
  --database-only "${CMAKE_COMMAND}" -E env "CHAT_TEST_SERVER=$<TARGET_FILE:server>"
  "$<TARGET_FILE:chat_startup_tests>" --gtest_filter=ServerStartup.CFG*)
chat_python_test(integration.http.safe_defaults "integration;http" 150 tests.support.run_with_server
  --database-only "${CMAKE_COMMAND}" -E env "CHAT_TEST_SERVER=$<TARGET_FILE:server>"
  "$<TARGET_FILE:chat_startup_tests>" --gtest_filter=ServerStartup.SafeDefaults_*)

chat_test_executable(chat_service_tests core/service_integration_test.cc)
chat_python_test(integration.generation.output "integration;chat;db" 150 tests.support.run_with_server
  --database-only "$<TARGET_FILE:chat_service_tests>" --gtest_filter=GenerationService.*)
set_tests_properties(integration.generation.output PROPERTIES
  ENVIRONMENT "no_proxy=127.0.0.1;NO_PROXY=127.0.0.1")
chat_python_test(integration.storage.restart "integration;storage;db" 150 tests.support.run_with_server
  --database-only "$<TARGET_FILE:chat_service_tests>" --gtest_filter=StorageService.*)

chat_test_executable(chat_api_tests core/api_integration_test.cc)
chat_python_test(integration.core.api "integration;core;auth;chat" 150 tests.support.run_with_server
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_api_tests>"
  --gtest_filter=AccountHttp.*:ApiHttp.*:ChatHttp.*)
chat_python_test(integration.auth.admin_accounts "integration;auth;core" 90 tests.support.run_with_server
  --admin --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_api_tests>" --gtest_filter=AdminHttp.*)
chat_python_test(integration.core.multi_instance "integration;core;auth;chat" 150 tests.support.run_with_server
  --peer --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_api_tests>" --gtest_filter=MultiInstanceHttp.*)
chat_python_test(integration.auth.session_expiry "integration;auth" 90 tests.support.run_with_server
  --session-idle 2 --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_api_tests>"
  --gtest_filter=IdleSessionHttp.*)
chat_python_test(integration.auth.login_window "integration;auth" 90 tests.support.run_with_server
  --login-window 3 --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_api_tests>"
  --gtest_filter=LoginWindowHttp.*)

chat_test_executable(chat_library_tests library/library_integration_test.cc)
chat_python_test(integration.library.api "integration;library" 90 tests.support.run_with_server
  --default-library-storage --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_library_tests>" --gtest_filter=LibraryHttp.*)
chat_python_test(integration.library.limits "integration;library" 90 tests.library.limits_fixture
  --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_library_tests>")
chat_python_test(integration.library.storage_migration "integration;library" 90 tests.library.storage_migration_fixture
  --server "$<TARGET_FILE:server>")

set(CHAT_TEST_CHROMIUM "" CACHE FILEPATH "Chromium or Chrome executable for the browser tests")
set(CHAT_TEST_NGINX "" CACHE FILEPATH "Nginx executable for the browser proxy-origin regression")
if(CHAT_TEST_CHROMIUM)
  function(chat_browser_test name area module)
    chat_python_test("browser.${name}" "browser;${area}" 240 "${module}"
      "--${NET_BACKEND}" "$<TARGET_FILE:server>" ${ARGN}
    )
  endfunction()

  chat_browser_test(account_switch auth tests.auth.account_switch
    --chromium "${CHAT_TEST_CHROMIUM}")
  chat_browser_test(admin_turnstile auth tests.auth.admin_turnstile
    --browser "${CHAT_TEST_CHROMIUM}")
  chat_browser_test(chat_credential auth tests.auth.chat_credential_browser
    --chromium "${CHAT_TEST_CHROMIUM}")
  chat_browser_test(user_turnstile auth tests.auth.user_login_turnstile
    --case browser --browser "${CHAT_TEST_CHROMIUM}")
  chat_browser_test(model_restore chat tests.chat.conversation_model_restore
    --browser-only --chromium "${CHAT_TEST_CHROMIUM}")
  chat_python_test(browser.stream_limits "browser;chat" 120 tests.chat.stream_size_fixture
    --server "$<TARGET_FILE:server>" --chromium "${CHAT_TEST_CHROMIUM}")
  chat_python_test(browser.chat_rendering "browser;chat" 120 tests.chat.browser_rendering
    --server "$<TARGET_FILE:server>" --chromium "${CHAT_TEST_CHROMIUM}")
  chat_python_test(browser.interrupted_reply "browser;chat" 120 tests.chat.continue_reply_fixture
    --server "$<TARGET_FILE:server>" --chromium "${CHAT_TEST_CHROMIUM}")
  chat_python_test(browser.library "browser;library" 120 tests.library.browser
    --server "$<TARGET_FILE:server>" --chromium "${CHAT_TEST_CHROMIUM}")
  foreach(browser_case landing-page conversation-rename scroll-top-anchor thinking-toggle composer-and-sidebar chat-attachments)
    string(REPLACE "-" "_" test_name "${browser_case}")
    chat_python_test("browser.${test_name}" "browser;chat" 120 tests.chat.browser_ux
      --server "$<TARGET_FILE:server>" --chromium "${CHAT_TEST_CHROMIUM}" "${browser_case}")
  endforeach()
  if(CHAT_TEST_NGINX)
    chat_python_test(browser.proxy_origin "browser;http" 120 tests.http.proxy_origin
      --server "$<TARGET_FILE:server>" --chromium "${CHAT_TEST_CHROMIUM}" --nginx "${CHAT_TEST_NGINX}")
  endif()
endif()
chat_test_executable(chat_email_tests auth/email_integration_test.cc)
chat_python_test(integration.auth.email "integration;auth" 90 tests.support.run_with_server
  --smtp trusted --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_email_tests>"
  --gtest_filter=EmailHttp.*)
chat_python_test(integration.auth.email_tls "integration;auth" 60 tests.support.run_with_server
  --smtp untrusted --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_email_tests>"
  --gtest_filter=EmailTlsHttp.*)
chat_python_test(integration.auth.email_starttls "integration;auth" 60 tests.support.run_with_server
  --smtp starttls --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_email_tests>"
  --gtest_filter=EmailHttp.UsesSmtpAuthenticationAndEncodesTheSenderDisplayName)
chat_python_test(integration.auth.email_ipv6 "integration;auth" 60 tests.support.run_with_server
  --smtp ipv6 --server "$<TARGET_FILE:server>" "$<TARGET_FILE:chat_email_tests>"
  --gtest_filter=EmailHttp.UsesSmtpAuthenticationAndEncodesTheSenderDisplayName)
