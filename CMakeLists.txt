cmake_minimum_required(VERSION 3.23)
project(chat LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
find_package(OpenSSL REQUIRED)
find_package(ICU REQUIRED COMPONENTS i18n uc)
include(FetchContent)
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(DISABLE_TESTS ON)
FetchContent_Declare(hiredis
  URL https://github.com/redis/hiredis/archive/refs/tags/v1.3.0.tar.gz
  URL_HASH SHA256=25cee4500f359cf5cad3b51ed62059aadfc0939b05150c1f19c7e2829123631c)
FetchContent_MakeAvailable(hiredis)

# redis-plus-plus 需要 hiredis/hiredis.h 形式的头文件和可查找的 CMake package。
set(HIREDIS_BUILD_INCLUDE "${hiredis_BINARY_DIR}/include")
file(GLOB HIREDIS_HEADERS "${hiredis_SOURCE_DIR}/*.h")
file(COPY ${HIREDIS_HEADERS} DESTINATION "${HIREDIS_BUILD_INCLUDE}/hiredis")
file(WRITE "${hiredis_BINARY_DIR}/hiredis-config.cmake"
  "set(hiredis_FOUND TRUE)\nset(hiredis_INCLUDE_DIRS \"${HIREDIS_BUILD_INCLUDE}\")\n")
set(hiredis_DIR "${hiredis_BINARY_DIR}")
set(REDIS_PLUS_PLUS_BUILD_SHARED OFF)
set(REDIS_PLUS_PLUS_BUILD_TEST OFF)
FetchContent_Declare(redis_plus_plus
  URL https://github.com/sewenew/redis-plus-plus/archive/refs/tags/1.3.15.tar.gz
  URL_HASH SHA256=e9288fda74f1501c62dd9ab7d6a8dc67de51aa4d5b7c71770baa51987a945941)
FetchContent_MakeAvailable(redis_plus_plus)

FetchContent_Declare(fmt
  URL https://github.com/fmtlib/fmt/archive/refs/tags/11.2.0.tar.gz
  URL_HASH SHA256=bc23066d87ab3168f27cef3e97d545fa63314f5c79df5ea444d41d56f962c6af)
FetchContent_MakeAvailable(fmt)
set(SOCI_LTO OFF)
set(WITH_BOOST OFF)
set(SOCI_MYSQL ON)
foreach(backend DB2 EMPTY FIREBIRD ODBC ORACLE POSTGRESQL SQLITE3)
  set(SOCI_${backend} OFF)
endforeach()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
FetchContent_Declare(soci
  URL https://github.com/SOCI/soci/archive/refs/tags/v4.1.4.tar.gz
  URL_HASH SHA256=144f017cccc2e2d806badb3313d6ab3c67a1925bccaa747a46fb3907108a615d)
FetchContent_MakeAvailable(soci)
set(NET_BACKEND "proactor" CACHE STRING "Network backend (proactor or reactor)")
set(CHAT_BUILD_TAG "" CACHE STRING "Build version tag injected into server binary")
set(CHAT_BUILD_COMMIT "" CACHE STRING "Build short git commit injected into server binary")

set(CHAT_BUILD_TAG_VALUE "${CHAT_BUILD_TAG}")
set(CHAT_BUILD_COMMIT_VALUE "${CHAT_BUILD_COMMIT}")
if(CHAT_BUILD_TAG_VALUE STREQUAL "" OR CHAT_BUILD_COMMIT_VALUE STREQUAL "")
  find_package(Git QUIET)
endif()
if(CHAT_BUILD_TAG_VALUE STREQUAL "")
  if(GIT_FOUND)
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_SOURCE_DIR}" describe --tags --always --dirty
      OUTPUT_VARIABLE CHAT_GIT_TAG
      RESULT_VARIABLE CHAT_GIT_TAG_RC
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
    )
    if(CHAT_GIT_TAG_RC EQUAL 0 AND NOT CHAT_GIT_TAG STREQUAL "")
      set(CHAT_BUILD_TAG_VALUE "${CHAT_GIT_TAG}")
    endif()
  endif()
  if(CHAT_BUILD_TAG_VALUE STREQUAL "")
    set(CHAT_BUILD_TAG_VALUE "dev")
  endif()
endif()
if(CHAT_BUILD_COMMIT_VALUE STREQUAL "")
  if(GIT_FOUND)
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_SOURCE_DIR}" rev-parse --short=8 HEAD
      OUTPUT_VARIABLE CHAT_GIT_COMMIT
      RESULT_VARIABLE CHAT_GIT_COMMIT_RC
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
    )
    if(CHAT_GIT_COMMIT_RC EQUAL 0 AND NOT CHAT_GIT_COMMIT STREQUAL "")
      set(CHAT_BUILD_COMMIT_VALUE "${CHAT_GIT_COMMIT}")
    endif()
  endif()
  if(CHAT_BUILD_COMMIT_VALUE STREQUAL "")
    set(CHAT_BUILD_COMMIT_VALUE "unknown")
  endif()
endif()
string(LENGTH "${CHAT_BUILD_COMMIT_VALUE}" CHAT_BUILD_COMMIT_LEN)
if(CHAT_BUILD_COMMIT_LEN GREATER 8)
  string(SUBSTRING "${CHAT_BUILD_COMMIT_VALUE}" 0 8 CHAT_BUILD_COMMIT_VALUE)
endif()

include_directories(backend)
set(NET_LIBRARIES pthread)
add_compile_options(-Wall -Wextra)

set(CHAT_LOGGING OFF)
if(CHAT_LOGGING)
  add_compile_definitions(LOGGING_DEBUG)
else()
  add_compile_definitions(LOGGING_RELEASE)
endif()

if(NET_BACKEND STREQUAL "proactor")
  add_compile_definitions(CHAT_NET_PROACTOR=1)
  set(NET_LIBRARIES ${NET_LIBRARIES} uring)
endif()
link_libraries(${NET_LIBRARIES})

file(GLOB_RECURSE SERVER_SOURCES CONFIGURE_DEPENDS backend/*.cc)
file(GLOB_RECURSE NET_SOURCES CONFIGURE_DEPENDS backend/net/src/*.cc)
file(GLOB_RECURSE GENERATION_SOURCES CONFIGURE_DEPENDS backend/generation/src/*.cc)
list(REMOVE_ITEM SERVER_SOURCES ${NET_SOURCES} ${GENERATION_SOURCES})
list(REMOVE_ITEM SERVER_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/backend/main.cc")
add_library(chat_net STATIC ${NET_SOURCES})
add_library(llhttp STATIC backend/llhttp/src/api.c backend/llhttp/src/http.c backend/llhttp/src/llhttp.c)
target_include_directories(llhttp PUBLIC backend/llhttp/include)
target_compile_options(llhttp PRIVATE -Wno-unused-parameter)
add_library(chat_generation OBJECT ${GENERATION_SOURCES})
target_link_libraries(chat_generation PRIVATE OpenSSL::Crypto)
add_library(chat_backend STATIC ${SERVER_SOURCES})
target_link_libraries(chat_backend PUBLIC chat_net curl llhttp SOCI::MySQL redis++::redis++_static OpenSSL::Crypto)
target_link_libraries(chat_backend PRIVATE chat_generation ICU::i18n ICU::uc)
target_compile_definitions(chat_backend PUBLIC
  CHAT_BUILD_TAG="${CHAT_BUILD_TAG_VALUE}"
  CHAT_BUILD_COMMIT="${CHAT_BUILD_COMMIT_VALUE}"
  CHAT_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
option(CHAT_BUILD_TESTS "Build and register the chat tests" OFF)
option(CHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT "Allow loopback Siteverify in local regression binaries" OFF)
if(CHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT)
  target_compile_definitions(chat_backend PRIVATE CHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT)
endif()
add_executable(server backend/main.cc)
target_link_libraries(server PRIVATE chat_backend)

option(CHAT_TEST_COVERAGE "Instrument project C++ code for test coverage (GCC)" OFF)
if(CHAT_BUILD_TESTS)
  enable_testing()
  if(CHAT_TEST_COVERAGE)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      message(FATAL_ERROR "CHAT_TEST_COVERAGE requires GCC")
    endif()
    target_compile_options(chat_net PRIVATE --coverage -O0 -g1 -fprofile-abs-path)
    target_compile_options(chat_generation PRIVATE --coverage -O0 -g1 -fprofile-abs-path)
    target_compile_options(chat_backend PUBLIC --coverage -O0 -g1 -fprofile-abs-path)
    target_link_options(chat_backend INTERFACE --coverage)
  endif()
  add_subdirectory(tests)
endif()

# 在构建目录中用 make reactor / make proactor 切换后端并编译。
foreach(backend reactor proactor)
  add_custom_target(${backend}
    COMMAND ${CMAKE_COMMAND} -S "${CMAKE_SOURCE_DIR}" -B "${CMAKE_BINARY_DIR}" -DNET_BACKEND=${backend}
    COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}" --target server
    USES_TERMINAL
    VERBATIM
  )
endforeach()
