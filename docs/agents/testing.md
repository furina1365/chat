# 测试指南

- 测试统一放在 `tests/`，按用户行为所属的功能组织。可独立验证的 C++ 行为写为 GoogleTest 单测，访问服务器或数据库的 GoogleTest 文件以 `_integration_test.cc` 结尾。
- 在单独构建目录启用 `CHAT_BUILD_TESTS`，用 `ctest --test-dir <构建目录> -L '^unit$' --output-on-failure` 运行全部单测。组件边界、用例映射和覆盖率命令见[测试文档](../testing.md)。
- 改动网络、SSE 或共用服务流程时，分别用 Reactor 和 Proactor 的构建运行 CTest 集成用例。以 `ctest -N` 查找用例，以 `-R` 或 `-L` 选跑受影响用例。
- 使用共用的测试配置、服务器进程和隔离数据库。默认连接本机 MySQL 和 Redis。显式设置 `CHAT_TEST_DATABASES=auto` 可启用复用容器回退。
- 记录发布涉及的 P0 和 P1 用例及环境，按需另外运行 `browser`、`database` 和 `release` 标签。
