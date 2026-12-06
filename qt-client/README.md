# Chat Qt 桌面客户端

用现有 Chat 账号登录后，可以选模型、新建对话、浏览历史、接收流式回复和停止生成。客户端从服务端读取和保存对话，和网页版共用账号及历史记录。

![Chat Qt 桌面客户端中的对话、公式和代码块](../docs/assets/chat-qt-desktop.png)

## 从 Release 安装

每次推送版本标签，GitHub Actions 会构建 Ubuntu 24.04 的 `amd64` 和 `arm64` 安装包，并和服务端部署包一起上传。下载与系统架构匹配的 `.deb`，在下载目录运行下面的命令，将 `vX.Y.Z` 换成实际版本。[GitHub Releases](https://github.com/furina1365/chat/releases)

```bash
sudo apt install ./chat-qt-vX.Y.Z-linux-$(dpkg --print-architecture).deb
```

安装后可从应用菜单打开 **Chat Qt**，也可以在终端运行 `chat-qt`。发往 `master` 的 PR 会在同样的两种架构上自动编译客户端并检查打包。

## 构建与运行

需要 C++17 编译器、CMake 3.23+ 和 Qt 6.2+ 的 Widgets、Network、WebEngine Widgets 模块。在 Ubuntu 上可用 `sudo apt install qt6-base-dev qt6-webengine-dev` 安装 Qt 开发包。

在仓库根目录执行：

```bash
cmake -S qt-client -B build-qt-client -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build-qt-client --parallel 4
./build-qt-client/chat-qt
```

使用独立安装的 Qt SDK 时，可在配置命令中通过 `-DCMAKE_PREFIX_PATH=/path/to/Qt/6.x/gcc_64` 指定 SDK 路径。客户端直接打包仓库中的 Markdown 脚本和字体，构建时可使用现有的 `frontend/vendor/` 资源。

在 VS Code 中，把 `${workspaceFolder}/build-qt-client/compile_commands.json` 加入工作区的 `C_Cpp.default.compileCommands`，即可让 C++ 扩展读取 Qt 客户端的编译参数。后端的编译数据库可以保留在同一个数组中。

在 Ubuntu 上运行 `cmake --install build-qt-client --prefix "$HOME/.local"`，即可从应用菜单打开 **Chat Qt**，并在 Dock 中显示 Chat 图标。桌面会话的 `PATH` 需要包含 `~/.local/bin`。

## 连接服务

首次启动会创建客户端配置文件。在 Linux 上默认位于 `~/.config/chat-qt/config.json`，设置了 `XDG_CONFIG_HOME` 时使用该目录。修改 `server_url` 后重启客户端。配置有误时，可以从登录页直接打开配置文件。

```json
{
  "server_url": "http://127.0.0.1:53411"
}
```

也可以通过 `./build-qt-client/chat-qt --config /path/to/config.json` 指定已有配置文件。远程服务请使用 HTTPS。通过本地 HTTP 连接时，服务应使用 `auth.secure_cookie: false`。

本版支持 `auth.turnstile.enabled: false` 的部署。启用了 Turnstile 的实例会在登录页提示使用网页版。客户端在进程内保留登录 Cookie，重启后需要重新登录。

点击「新建对话」后发送首条消息即可创建记录。用「发送」按钮或 `Enter` 提交，按 `Shift+Enter` 换行。

右上角可以切换深浅色，客户端会记住主题。左上角的侧栏按钮可收起或展开历史。答复和展开的思考过程会在生成时逐步排版。公式、代码高亮和 SVG 使用网页端的 KaTeX、Highlight.js 和 SVG 清理规则。HTML 代码块可在源码与内嵌预览之间切换，内联脚本在独立的 WebEngine 页面里运行，预览无法访问聊天会话、外部网络和本地文件。点击思考区标题可以展开或收起内容。流式思考在自己的滚动区贴底跟随，上翻会暂停，回到底部附近会恢复。重新展开已完成的思考会从头显示。回复底部可以复制原文、切换版本，在最新回复上还可以重新生成，或在服务允许时继续生成。代码块有单独的复制按钮。

把鼠标移到侧栏对话上可以重命名或删除，双击顶部的对话标题也能重命名。生成期间可以切换到其他对话，各对话保留自己的草稿和生成状态。

可从同一个菜单选择模型和思考强度。支持的档位由服务器提供，打开历史对话时会恢复最近一条已记录的模型和档位。

左下角的账号菜单显示个人和全站最近 24 小时的 Token 用量，也能修改用户名和密码、管理邮箱和已登录设备，或退出登录。
