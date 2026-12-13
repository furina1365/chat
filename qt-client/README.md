# Chat Qt 桌面客户端

桌面窗口使用 Qt WebEngine 加载 `server_url` 下的 Chat 首页。登录、对话、历史、资料库和主题都由同一套 Web 前端提供。服务端更新前端后，刷新窗口即可使用新版。

![Chat Qt 桌面客户端的夜间首页](../docs/assets/chat-qt-desktop.png)

## 从 Release 安装

每次推送版本标签，GitHub Actions 会构建 Ubuntu 24.04 的 `amd64` 和 `arm64` 安装包，并和服务端部署包一起上传。下载与系统架构匹配的 `.deb`，在下载目录运行下面的命令，将 `vX.Y.Z` 换成实际版本。[GitHub Releases](https://github.com/furina1365/chat/releases)

```bash
sudo apt install ./chat-qt-vX.Y.Z-linux-$(dpkg --print-architecture).deb
```

安装后可从应用菜单打开 **Chat Qt**，也可以在终端运行 `chat-qt`。在发往 `master` 的 PR、推送到 `master` 和发布版本时，CI 会在这两种架构上编译、运行回归、安装 DEB 并从安装路径启动客户端。

## 构建与运行

需要 C++17 编译器、CMake 3.23+ 和 Qt 6.4+ 的 Widgets、Network、WebEngine Widgets 模块。在 Ubuntu 上可用 `sudo apt install qt6-base-dev qt6-webengine-dev` 安装 Qt 开发包。

在仓库根目录执行：

```bash
cmake -S qt-client -B build-qt-client -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build-qt-client --parallel 4
./build-qt-client/chat-qt
```

使用独立安装的 Qt SDK 时，可在配置命令中通过 `-DCMAKE_PREFIX_PATH=/path/to/Qt/6.x/gcc_64` 指定 SDK 路径。正式客户端只打包桌面窗口和应用图标，网页、背景、脚本和字体由服务器提供。开发时从仓库根目录运行 `./build/server`，再启动客户端。

在 VS Code 中，把 `${workspaceFolder}/build-qt-client/compile_commands.json` 加入工作区的 `C_Cpp.default.compileCommands`，即可让 C++ 扩展读取 Qt 客户端的编译参数。后端的编译数据库可以保留在同一个数组中。

在 Ubuntu 上运行 `cmake --install build-qt-client --prefix "$HOME/.local"`，即可从应用菜单打开 **Chat Qt**，并在 Dock 中显示 Chat 图标。桌面会话的 `PATH` 需要包含 `~/.local/bin`。

## 运行测试

默认的 Qt 测试在无窗口模式下运行。窗口用例连接本机模拟 HTTP 服务，加载仓库中的真实前端资源。

```bash
cmake -S qt-client -B build-qt-client -DCHAT_QT_BUILD_TESTS=ON
cmake --build build-qt-client --parallel 4
ctest --test-dir build-qt-client -L '^qt$' --no-tests=error --output-on-failure
```

单独运行 `ctest --test-dir build-qt-client -R '^qt\.webengine$' --output-on-failure` 会启动正式可执行文件，并测试 WebEngine 窗口。用例覆盖默认配置与 `--config`、断线重连、跨站跳转、主题迁移、资源按需加载、公式与代码高亮、草稿、回复版本、停止与断流恢复、资料库和会话失效。旧版 Widgets 窗口及其离线渲染器 `qt.renderer` 仅用于回归测试。

### 连接真实服务端

先[构建服务端并准备本机测试数据库](../docs/testing.md#9-自动化组织与验收标准)。在仓库根目录指定服务端程序即可启用 `qt.live`。下例使用 Reactor 构建。

```bash
cmake -S qt-client -B build-qt-e2e -DCHAT_QT_BUILD_TESTS=ON \
  -DCHAT_QT_TEST_SERVER="$PWD/build-reactor/server"
cmake --build build-qt-e2e --target chat-qt-live-tests --parallel 4
CHAT_TEST_DATABASES=local ctest --test-dir build-qt-e2e -R '^qt\.live$' --no-tests=error --output-on-failure
```

测试在回环地址启动独立服务和模拟模型，使用临时用户目录、测试库和 Redis 命名空间。它通过 Qt 键鼠事件登录并发送问题，检查模型只收到一次请求，再验证 F5 刷新、剪贴板、文件选择与下载、重启后保留主题且需要重新登录。

## 连接服务

首次启动会创建客户端配置文件。在 Linux 上默认位于 `~/.config/chat-qt/config.json`，设置了 `XDG_CONFIG_HOME` 时使用该目录。修改 `server_url` 后重启客户端。配置有误或服务暂不可用时，可在错误页打开配置文件。修正地址或启动服务后，点击「重新连接」会重新读取配置。

```json
{
  "server_url": "http://127.0.0.1:53411"
}
```

也可以通过 `./build-qt-client/chat-qt --config /path/to/config.json` 指定已有配置文件。远程服务请使用 HTTPS。通过本地 HTTP 连接时，服务应使用 `auth.secure_cookie: false`。

请填写 Chat 服务的根地址，包含协议、主机和可选端口。该地址需要同时提供 Web 页面、静态文件和 API。若服务将 HTTP 重定向至 HTTPS，请直接填写最终的 HTTPS 地址。

## 桌面行为

- 主题偏好和静态资源缓存按服务器地址隔离。首次访问沿用原客户端的深色设置，此后以网页上的选择为准。每个地址的 HTTP 缓存上限为 32 MiB。
- 登录 Cookie 仅保留在内存中。刷新窗口会保留会话，退出程序后需要重新登录。客户端与系统浏览器分别登录。
- 右上角可切换深浅主题。按 `Enter` 发送，`Shift+Enter` 换行，`F5` 刷新。复制按钮可将回复写入系统剪贴板。
- 点击文档或回复中的外部网页链接时，使用系统浏览器打开。下载附件、资料库文件和导出的 PDF 时，由系统对话框选择保存位置。
