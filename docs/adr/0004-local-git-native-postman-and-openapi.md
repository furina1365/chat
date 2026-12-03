# 采用零云端本地 Git 原生 Postman 与 OpenAPI 三元契约

单文件导出的旧版 Postman JSON 在 Git 中难以按接口审查，且容易脱离日常开发老化；若改用 Postman Cloud 工作区同步，则会把本地开发与 CI 绑定到外部账号、API Key 和云端治理服务。本项目将 Postman 仅作为本地 Git 原生（v3 按实体拆分 YAML）的 API 开发与测试工具，完全零云端依赖，本地和 CI 均离线校验与运行。仓库内同时维护三份职责清晰的资产：OpenAPI 3.1 Spec 作为生产接口的机器可读权威定义，Postman v3 集合承接可执行请求、代表性响应示例与行为断言，`docs/api.md` 保留为人类与 Agent 阅读的协议说明文档，并由静态一致性门禁和 CI 隔离回归防止三者与后端实现漂移。

[需求 #102](https://github.com/furina1365/chat/issues/102) · [实现规格 #103](https://github.com/furina1365/chat/issues/103)
