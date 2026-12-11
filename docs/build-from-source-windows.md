# Windows 从源码构建 UUchat

本文从 GitHub 克隆开始，带你在自己的 Windows 电脑上构建 UUchat 服务端和 Qt 客户端。构建产物、依赖生成文件和临时数据库都留在本机 `.work` 或 Docker 卷中；GitHub 仓库只保存源码、SQL 和说明文档。

项目已发布 [UUchat v1.0.0 Windows x64 演示包](https://github.com/Karl-Heinrich-Marx-520/UUchat/releases/download/v1.0.0/UUchat-1.0.0-windows-x64.zip)，普通使用者可下载解压后双击 `启动UUchat.cmd`。首次启动需要 Docker Desktop，并联网下载 MySQL 8.4 和 Redis 7 镜像；完整使用步骤见[使用与展示教程](personal-ai-agent-im-user-guide.md)。本文供希望从源码构建或修改项目的开发者使用：服务端使用 MSVC x64，客户端使用 Qt 6.5 或更高版本的 Windows Kit。构建步骤在项目开发环境验证过，不表示已在所有 Windows 版本或全新电脑上完成验证。

## 1. 安装构建工具

安装以下工具：

- Visual Studio 2022 或更新版本，勾选“使用 C++ 的桌面开发”、MSVC x64 工具集和 Windows SDK。
- CMake 3.20 或更新版本，以及 Git。
- Qt 6.5 或更新版本，包含 Qt Creator、CMake 集成、MinGW 64-bit Kit 和 Core、Widgets、Network、Sql 模块。客户端源码不依赖 MinGW 服务端；服务器仍使用 MSVC。
- Docker Desktop，用于本机运行 MySQL 8.4 和 Redis 7。
- vcpkg，用于提供服务端依赖。

打开“Developer PowerShell for VS 2022”，确认工具可用：

```powershell
git --version
cmake --version
cl
docker --version
```

## 2. 克隆项目并准备 vcpkg 依赖

以下示例把代码放在 `D:\dev\UUchat`，你可以改成自己的目录：

```powershell
git clone https://github.com/Karl-Heinrich-Marx-520/UUchat.git D:\dev\UUchat
cd D:\dev\UUchat
```

项目使用 Boost 1.91.0 的 Boost.MySQL、Asio 和 UUID，并从 vcpkg 安装对应组件、Redis++、spdlog、JSON 和 OpenSSL。`boost-uuid` 提供 ChatServer 所需的 `boost/uuid/random_generator.hpp`；只安装 `boost-mysql` 不会保证该头文件可用：

```powershell
git clone https://github.com/microsoft/vcpkg.git D:\dev\vcpkg
D:\dev\vcpkg\bootstrap-vcpkg.bat
D:\dev\vcpkg\vcpkg.exe install boost-asio:x64-windows boost-uuid:x64-windows boost-mysql:x64-windows redis-plus-plus:x64-windows spdlog:x64-windows nlohmann-json:x64-windows openssl:x64-windows
```

请使用同一个 vcpkg 根目录完成安装和后续 CMake 配置。vcpkg 及下载的依赖不会复制进 UUchat 仓库。

## 3. 构建 gRPC 代码生成器与库

GateServer 仍保留验证码 RPC 适配库，StatusServer 和 ChatServer 使用 gRPC 管理节点目录。注册、登录和聊天运行时不需要启动验证码服务器，但构建 GateServer 仍需要 gRPC 的头文件、Protocol Buffers 生成器、gRPC C++ 插件和 MSVC Release 库。

```powershell
git clone --recurse-submodules https://github.com/grpc/grpc.git D:\dev\grpc
cmake -S D:\dev\grpc -B D:\dev\grpc-build `
  -G "Visual Studio 17 2022" -A x64 `
  -DgRPC_INSTALL=OFF -DgRPC_BUILD_TESTS=OFF
cmake --build D:\dev\grpc-build --config Release --parallel 4
```

这项首次构建会编译 gRPC 及其第三方子模块，所需时间和磁盘空间明显多于 UUchat 自身。构建完成后，确认以下文件存在：

```text
D:\dev\grpc\include\grpcpp\grpcpp.h
D:\dev\grpc-build\third_party\protobuf\Release\protoc.exe
D:\dev\grpc-build\Release\grpc_cpp_plugin.exe
```

后面的 UUchat CMake 命令会从 `D:\dev\grpc` 读取 gRPC 和第三方头文件，从 `D:\dev\grpc-build` 读取生成器和 Release 库。

## 4. 构建服务端

在项目根目录打开 Developer PowerShell，先设置本机依赖目录。路径只在本次 PowerShell 会话中使用：

```powershell
$vcpkgRoot = 'D:/dev/vcpkg'
$grpcSourceRoot = 'D:/dev/grpc'
$grpcBuildRoot = 'D:/dev/grpc-build'
$boostRoot = "$vcpkgRoot/installed/x64-windows/include"
$jsonInclude = "$vcpkgRoot/installed/x64-windows/include"
$vcpkgPackages = "$vcpkgRoot/installed/x64-windows"
$generator = 'Visual Studio 17 2022'
```

分别配置 3 个服务。`UUCHAT_*` 参数把依赖位置传给 CMake，构建目录统一放在被 Git 忽略的 `.work/build/` 下：

```powershell
cmake -S server/StatusServer -B .work/build/StatusServer `
  -G $generator -A x64 "-DCMAKE_PREFIX_PATH=$vcpkgPackages" `
  "-DUUCHAT_VCPKG_ROOT=$vcpkgRoot" "-DUUCHAT_BOOST_ROOT=$boostRoot" `
  "-DUUCHAT_GRPC_SOURCE_ROOT=$grpcSourceRoot" "-DUUCHAT_GRPC_BUILD_ROOT=$grpcBuildRoot"

cmake -S server/ChatServer -B .work/build/ChatServer-msvc `
  -G $generator -A x64 "-DCMAKE_PREFIX_PATH=$vcpkgPackages" `
  "-DUUCHAT_VCPKG_ROOT=$vcpkgRoot" "-DUUCHAT_BOOST_ROOT=$boostRoot" `
  "-DUUCHAT_JSON_INCLUDE_DIR=$jsonInclude" `
  "-DUUCHAT_GRPC_SOURCE_ROOT=$grpcSourceRoot" "-DUUCHAT_GRPC_BUILD_ROOT=$grpcBuildRoot"

cmake -S server/GateServer -B .work/build/GateServer-msvc `
  -G $generator -A x64 "-DCMAKE_PREFIX_PATH=$vcpkgPackages" `
  "-DUUCHAT_VCPKG_ROOT=$vcpkgRoot" "-DUUCHAT_BOOST_ROOT=$boostRoot" `
  "-DUUCHAT_JSON_INCLUDE_DIR=$jsonInclude" `
  "-DUUCHAT_GRPC_SOURCE_ROOT=$grpcSourceRoot" "-DUUCHAT_GRPC_BUILD_ROOT=$grpcBuildRoot"
```

再构建 Release：

```powershell
cmake --build .work/build/StatusServer --config Release --target StatusServer --parallel 4
cmake --build .work/build/ChatServer-msvc --config Release --target ChatServer --parallel 4
cmake --build .work/build/GateServer-msvc --config Release --target GateServer --parallel 4
```

主要可执行文件生成在各自构建目录的 `Release` 子目录。服务需要旁边的 DLL 和配置文件才能运行，不要只复制 EXE。vcpkg 的运行时 DLL 目录也需要加入启动进程的 `PATH`，见第 7 节。

如果 CMake 报告找不到 Boost、Redis++ 或 spdlog，先确认 `-DCMAKE_PREFIX_PATH` 指向 vcpkg 的 `installed/x64-windows` 目录，且每个包含 PowerShell 变量的 `-D...=$name` 参数都用双引号包住；如果找不到 gRPC、`protoc.exe` 或 `grpc_cpp_plugin.exe`，确认 gRPC 源码目录与构建目录没有填反。

## 5. 构建 Qt 客户端

在 Qt 安装器中确认已安装一个完整的 Qt 6 Windows Kit。以下例子使用 MinGW 64-bit；把 Qt 路径和 MinGW 版本改成你本机安装位置：

```powershell
$qtRoot = 'D:/Qt/6.11.0/mingw_64'
$mingwRoot = 'D:/Qt/Tools/mingw1310_64'
$env:Path = "$mingwRoot/bin;$qtRoot/bin;$env:Path"

cmake -S client/UUchat -B .work/client-build `
  -G "MinGW Makefiles" "-DCMAKE_MAKE_PROGRAM=$mingwRoot/bin/mingw32-make.exe" `
  "-DCMAKE_PREFIX_PATH=$qtRoot"
cmake --build .work/client-build --parallel 4
```

也可以在 Qt Creator 中打开 `client/UUchat/CMakeLists.txt`，选择已安装的 Qt Windows Kit，并把构建目录设置为仓库内的 `.work/client-build`。MSVC 客户端 Kit 也可使用，但必须选择与该 Qt Kit 配套的编译器；不能混用 Qt 的 MinGW 库和 MSVC 链接器。

直接从构建目录启动时，Qt Kit 的 DLL 和平台插件应在 `PATH` 中：

```powershell
Start-Process .work/client-build/UUchat.exe
```

若只想体验完整系统，请直接使用本页顶部的 Windows x64 演示包。开发者需要单独分发自己构建的客户端时，可使用 Qt 的 `windeployqt` 部署工具，或运行 Release 构建生成的 CMake install 部署脚本；部署目录需保留 Qt Network、Qt Sql、QSQLITE 驱动、TLS 后端、平台插件、图片资源和 `config.ini`，只发送 `UUchat.exe` 无法运行。

## 6. 启动 MySQL 和 Redis

在项目根目录复制本地环境模板并修改密码：

```powershell
Copy-Item .env.example .env
notepad .env
```

将 `MYSQL_ROOT_PASSWORD` 和 `UUCHAT_MYSQL_PASSWORD` 替换为仅供本机开发使用的值；`.env` 已加入 `.gitignore`，不要提交它。然后启动数据库容器：

```powershell
docker compose up -d
docker compose ps
```

首次启动 MySQL 时，Compose 会创建 `uuchat` 数据库和 `uuchat_dev` 应用账号，并按文件名顺序运行 `server/common/mysql/schema/` 中的 4 个建表脚本。MySQL 数据保存在 Docker 命名卷中；再次启动时不会重跑初始化 SQL。Redis 监听 `127.0.0.1:6379`，供 GateServer、StatusServer 和 ChatServer 连接。

在启动 GateServer 和 ChatServer 的 PowerShell 会话中，把 `.env` 里同一个应用密码设置到进程环境：

```powershell
$env:UUCHAT_MYSQL_PASSWORD = '替换为 .env 中的 UUCHAT_MYSQL_PASSWORD 值'
$env:Path = "D:/dev/vcpkg/installed/x64-windows/bin;$env:Path"
```

## 7. 启动 3 节点演示

先在独立 PowerShell 窗口依次启动 StatusServer、3 个 ChatServer 和 GateServer。每个窗口都应加载上一步的 `PATH`；GateServer 和 ChatServer 窗口还要设置 `UUCHAT_MYSQL_PASSWORD`。

StatusServer：

```powershell
cd D:\dev\UUchat
$env:Path = "D:/dev/vcpkg/installed/x64-windows/bin;$env:Path"
& .work/build/StatusServer/Release/StatusServer.exe 127.0.0.1:50052
```

ChatServer 1、2、3 分别在 3 个窗口启动：

```powershell
cd D:\dev\UUchat
$env:Path = "D:/dev/vcpkg/installed/x64-windows/bin;$env:Path"
$env:UUCHAT_MYSQL_PASSWORD = '与本机 .env 相同的应用密码'
& .work/build/ChatServer-msvc/Release/ChatServer.exe 14514 2 127.0.0.1:50052
```

另外两个窗口分别把端口 `14514` 改为 `14515` 和 `14516`。

GateServer：

```powershell
cd D:\dev\UUchat
$env:Path = "D:/dev/vcpkg/installed/x64-windows/bin;$env:Path"
$env:UUCHAT_MYSQL_PASSWORD = '与本机 .env 相同的应用密码'
& .work/build/GateServer-msvc/Release/GateServer.exe 8080
```

GateServer 旁边的 CMake 构建会复制 `config.ini`，其中 StatusServer 地址默认为 `127.0.0.1:50052`。可在另一窗口检查网关：

```powershell
Invoke-RestMethod http://127.0.0.1:8080/health
```

## 8. 登录和演示 AI 私聊辅助

确认客户端程序旁的 `config.ini` 指向 `localhost:8080`，再启动客户端并注册两个演示账号，或使用项目所有者单独交付的演示账号：

```powershell
$env:Path = "D:/Qt/Tools/mingw1310_64/bin;D:/Qt/6.11.0/mingw_64/bin;$env:Path"
Start-Process .work/client-build/UUchat.exe
Start-Process .work/client-build/UUchat.exe
```

两个账号分别登录后可以互加好友并私聊。若要确定演示跨节点投递，检查两个 ChatServer 日志中的连接，并确认双方落在不同端口实例；节点选择按登录轮询，启动 3 个实例本身不保证某两个账号一定跨节点。

AI 私聊辅助默认使用 DeepSeek Chat Completions 接口。打开有消息的私聊，点击“AI 私聊辅助”，选择摘要、待办或回复草稿；首次使用时输入自己的 API Key。请求前可以检查并编辑最近 20 条上下文。模型草稿需要用户确认后才会放入输入框，仍须手动发送。消息文本会从客户端直接发送到第三方模型服务。

## 9. 停止与重置本机依赖

在每个服务窗口按 `Ctrl+C` 正常停止进程。之后停止 Docker 服务：

```powershell
docker compose down
```

`docker compose down` 会保留数据库和 Redis 命名卷。只有明确要删除本机演示数据库、账号、好友、消息和 Redis 状态时才运行：

```powershell
docker compose down --volumes
```

删除卷不可恢复。修改 `.env` 的数据库密码不会自动改掉已经初始化的数据卷中的账号密码。

## 10. 常见构建问题

| 现象 | 检查方向 |
|---|---|
| 找不到 `boost/uuid/random_generator.hpp` | vcpkg 是否安装 `boost-uuid:x64-windows`，并确认 `UUCHAT_BOOST_ROOT` 指向 vcpkg 的 `installed/x64-windows/include` |
| CMake 找不到 Boost.MySQL | vcpkg 是否安装 `boost-mysql:x64-windows`；配置命令是否使用正确的 toolchain 文件 |
| 找不到 `redis++.dll` 或 `hiredis.dll` | 服务进程的 `PATH` 是否包含 vcpkg `installed/x64-windows/bin` |
| 找不到 gRPC 头文件或 `.lib` | gRPC 是否用递归子模块克隆并完成 Release 构建；源码根目录和构建根目录参数是否正确 |
| `protoc.exe` 或 `grpc_cpp_plugin.exe` 不存在 | 确认按 Visual Studio x64 配置构建 gRPC，并检查文中列出的生成器路径 |
| 客户端缺少 Qt 平台插件或 DLL | 使用匹配的 Qt Kit 构建，或用 Qt 部署工具部署完整运行目录 |
| 客户端连接不上 GateServer | 检查服务端是否已启动、客户端 `config.ini` 是否为 `localhost:8080` |
| 登录提示没有可用 ChatServer | 确认 StatusServer 已启动且至少一个 ChatServer 成功登记 |

## 参考入口

- [项目 README](../README.md)
- [小白使用与展示教程](personal-ai-agent-im-user-guide.md)
- [阶段七分布式出口记录](handoff/stage-07-concurrency-exit.md)
- [阶段八 AI 私聊辅助出口记录](handoff/stage-08-private-chat-assistant-exit.md)

