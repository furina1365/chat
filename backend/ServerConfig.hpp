#pragma once

#include "db/MySql.hpp"
#include "db/Redis.hpp"
#include "auth/Config.hpp"
#include "library/Config.hpp"
#include "notify/Config.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

struct ServerConfig
{
  std::string host = "127.0.0.1";
  std::uint16_t port = 53411;
  bool enable_test_routes = false;
  int io_threads = 0; // 0：按 CPU 逻辑核数自动配置，不包含主线程。
  int worker_threads = 2;
  int business_threads = 4;
  int business_queue_size = 64;
  int model_queue_size = 8;
  int personal_token_quota = 1000000;
  int site_token_quota = 2000000;
  std::chrono::milliseconds generation_lease{300000};
  db::MySqlConfig mysql;
  db::RedisConfig redis;
  auth::Config auth;
  library::Config library;
  notify::Config notifications;
  std::string cookie_name = "session";
  bool secure_cookie = true;
  std::vector<std::string> allowed_origins;
};

ServerConfig LoadServerConfig(const char *path = "config.json");
