# Personal AI Agent 辅助多节点分布式 IM 即时通讯数据平台

## 给使用者的话

本教程面向第一次接触 UUchat 的使用者，带你准备本地依赖、构建程序、启动多节点聊天系统，并演示 Personal AI Agent 私聊辅助。当前 AI 功能包括对话摘要、待办提取和回复草稿；它会分析用户确认过的聊天文本，不会自行发送消息或操作账号。

第一次体验可下载 [UUchat v1.0.0 Windows x64 演示包](https://github.com/Karl-Heinrich-Marx-520/UUchat/releases/download/v1.0.0/UUchat-1.0.0-windows-x64.zip)。解压后双击 `启动UUchat.cmd`；首次运行需安装并启动 Docker Desktop、联网下载 MySQL 8.4 和 Redis 7 镜像，并设置本机数据库密码。启动器会启动 3 个 ChatServer、StatusServer、GateServer 和 Qt 客户端。没有预置账号，注册两个账号并互加好友后即可演示。AI 私聊辅助需要自备 DeepSeek API Key。

本教程第 3–5 节介绍在源码构建环境下手动启动依赖和服务；使用二进制包的读者可按压缩包内的 `README-先看这里.md` 操作，再从第 5 节查看私聊演示方式。

## 1. 先认识项目由什么组成

```text
Qt 桌面客户端
  ├─ HTTP 注册/登录 ───────────────> GateServer
  │                                  ├─ MySQL：账号
  │                                  ├─ Redis：Token
  │                                  └─ gRPC ──> StatusServer
  │                                                └─ Redis：节点和 Session 目录
  ├─ TCP 长连接 / ILV 消息 ────────> ChatServer 1、2、3
  │                                  ├─ MySQL：好友和聊天记录
  │                                  └─ Redis Pub/Sub：跨节点定向转发
  └─ HTTPS 模型请求 ───────────────> DeepSeek Chat Completions
```

GateServer 是登录入口。它校验账号后向 StatusServer 查询可用 ChatServer，把选中的地址和 Token 返回客户端。客户端再连接该节点并完成 TCP Token 认证。每个 ChatServer 维护自己的 TCP Session；StatusServer 通过 Redis 保存节点与用户在线位置。发送消息时，服务端将消息保存到 MySQL，再根据收件人位置在本机投递，或经 Redis Pub/Sub 发给目标实例。

AI 请求走独立链路：Qt 客户端把用户检查过的最近私聊文本直接发送到 DeepSeek 官方 HTTPS 接口，不经过 UUchat 服务端，也不会写入 UUchat 聊天记录。回复草稿需用户确认后放入输入框，仍由用户手动发送。

## 2. 展示前准备

从源码构建时，建议将仓库克隆到 `D:\dev\UUchat`；也可以使用其他目录。构建产物放在仓库的 `.work` 目录中，该目录是本机文件，不会从 GitHub 下载。数据库由 Docker Compose 启动，数据保存在 Docker 命名卷。

本机端口如下：

| 服务 | 端口 | 用途 |
|---|---:|---|
| Redis | 6379 | Token、节点和 Session 目录、跨节点通知 |
| MySQL | 3306 | 账号、好友和聊天记录 |
| StatusServer | 50052 | 节点与在线 Session 目录 |
| ChatServer 1–3 | 14514、14515、14516 | 客户端 TCP 长连接 |
| GateServer | 8080 | HTTP 注册与登录 |

验证码服务 VarifyGrpcServer 不属于注册、登录和聊天演示的运行前置服务，不需要启动。

## 3. 启动 MySQL 和 Redis

在项目根目录复制本机环境模板并修改密码：

```powershell
Copy-Item .env.example .env
notepad .env
docker compose up -d
docker compose ps
```

首次启动时，Docker Compose 创建 `uuchat` 数据库和 `uuchat_dev` 应用账号，并按文件名顺序导入 `server/common/mysql/schema/` 的 4 个建表文件。数据库数据保存在 Docker 命名卷。`.env` 只放本机，不要提交到 GitHub。

## 4. 启动服务端

先按[Windows 从源码构建教程](build-from-source-windows.md)完成构建。打开 5 个 PowerShell 窗口，从项目根目录运行服务，并在每个窗口保持服务进程运行。以下命令假定仓库在 `D:\dev\UUchat`、vcpkg 在 `D:\dev\vcpkg`；按本机位置调整路径。

在每个服务窗口设置 vcpkg 的运行时 DLL 路径：

```powershell
$env:Path = "D:/dev/vcpkg/installed/x64-windows/bin;$env:Path"
```

### 窗口 1：StatusServer

```powershell
cd D:\dev\UUchat
& .work/build/StatusServer/Release/StatusServer.exe 127.0.0.1:50052
```

### 窗口 2–4：3 个 ChatServer

每个窗口都要读取 `.env` 中的 MySQL 应用密码，并设置运行时 DLL 路径。三个实例分别监听 `14514`、`14515` 和 `14516`。

```powershell
cd D:\dev\UUchat
$env:UUCHAT_MYSQL_PASSWORD = (Get-Content .env | Where-Object { $_ -match '^UUCHAT_MYSQL_PASSWORD=' }) -replace '^UUCHAT_MYSQL_PASSWORD=', ''
$env:Path = "D:/dev/vcpkg/installed/x64-windows/bin;$env:Path"
& .work/build/ChatServer-msvc/Release/ChatServer.exe 14514 2 127.0.0.1:50052
```

另外两个窗口执行相同命令，分别将端口改成 `14515`、`14516`。参数依次表示监听端口、逻辑资源组数量和 StatusServer 地址。三个进程使用同一个 EXE，但会生成不同的实例 UUID。

### 窗口 5：GateServer

```powershell
cd D:\dev\UUchat
$env:UUCHAT_MYSQL_PASSWORD = (Get-Content .env | Where-Object { $_ -match '^UUCHAT_MYSQL_PASSWORD=' }) -replace '^UUCHAT_MYSQL_PASSWORD=', ''
$env:Path = "D:/dev/vcpkg/installed/x64-windows/bin;$env:Path"
& .work/build/GateServer-msvc/Release/GateServer.exe 8080
```

GateServer 旁的 `config.ini` 由 CMake 构建复制，StatusServer 默认地址为 `127.0.0.1:50052`。检查网关：

```powershell
Invoke-RestMethod http://127.0.0.1:8080/health
```

正常响应包含 `error: 0` 和 `msg: ok`。启动关系是 Redis/MySQL → StatusServer → ChatServer → GateServer → Qt。

## 5. 登录并展示多节点私聊

运行客户端：

```powershell
Start-Process .work/client-build/UUchat.exe
```

首次使用可以注册两个账号并建立好友关系，或使用项目所有者单独交付的演示账号。不要把演示密码放进公开仓库、截图或视频。两个账号登录后互发一条消息，并查看服务端窗口确认它们实际连接到了不同 ChatServer；StatusServer 按有效节点轮询分配，启动多个实例并不保证任意两个账号必然落在不同节点。

可以按以下链路讲解一次跨节点私聊：

```text
发送方 Qt
  -> 发送方 ChatServer 保存消息到 MySQL
  -> StatusServer 查询收件人所在实例
  -> Redis Pub/Sub 发布到目标 ChatServer 专属频道
  -> 目标 ChatServer 找到本地 Session 并发送给接收方 Qt
```

MySQL 持久化消息；Redis Pub/Sub 负责在线实时通知。Pub/Sub 不提供可靠重投，因此需要区分“消息已经保存”和“实时通知已经送达”。

## 6. 展示 Personal AI Agent 私聊辅助

打开一个有消息的私聊，点击聊天工具栏的“AI 私聊辅助”，选择总结私聊、提取待办或生成回复草稿。第一次使用时输入自己的 DeepSeek API Key；客户端仅在当前进程内存复用该密钥，退出后清除。

请求发出前，界面展示最近 20 条私聊文本供用户检查和编辑。摘要和待办只展示；回复草稿还要经过用户确认，确认后仅放入聊天输入框，仍需手动发送。私聊文本会直接发送给第三方模型服务，演示时使用非敏感内容，并删除不需要提供给模型的信息。

## 7. 面向评审或面试官的 5 分钟讲解

**第 1 分钟：项目定位。** 说明这是一个 C++20/Boost.Asio 多节点即时通信系统，带有 Personal AI Agent 私聊辅助。

**第 2 分钟：系统结构。** 展示 GateServer、StatusServer、多个 ChatServer、MySQL、Redis 和 Qt 客户端，说明各自的入口和职责。

**第 3 分钟：分布式消息。** 让两个账号登录到不同 ChatServer 并互发消息，解释 Session 目录查询和 Redis 定向转发路径。

**第 4 分钟：AI 辅助。** 演示可编辑的上下文、摘要或待办结果，以及回复草稿必须经用户确认。

**第 5 分钟：技术边界。** 说明已验证的是 Windows 同机多进程下的 3 节点投递；没有压力容量结论，Redis Pub/Sub 也不保证可靠重投。

## 8. 必须掌握的技术词汇

| 术语 | 含义 |
|---|---|
| HTTP | Qt 向 GateServer 注册或登录使用的请求协议 |
| TCP 长连接 | 客户端认证后与一个 ChatServer 保持的连接 |
| ILV 帧 | 包含消息类型、正文长度和 JSON 正文的应用层帧格式 |
| Token | GateServer 登录后签发、ChatServer 用于认证用户身份的随机凭据 |
| Session | ChatServer 上代表一条已认证客户端连接的对象 |
| StatusServer | 提供共享节点和用户在线 Session 位置目录的 gRPC 服务 |
| 租约 | 有效期有限、需要服务定期续期的在线记录 |
| Redis Pub/Sub | ChatServer 之间用于发布在线通知的机制 |
| MySQL | 保存账号、好友关系和私聊消息的关系型数据库 |
| 最近 20 条上下文 | 客户端整理给模型的当前会话内容，不是账号完整聊天历史 |

## 9. 常见问题与停止方式

**登录时没有可用节点。** 检查 StatusServer 和至少一个 ChatServer 是否启动成功、Redis 是否可用。

**GateServer 或 ChatServer 提示 MySQL 密码缺失。** 在对应窗口从 `.env` 重新设置 `UUCHAT_MYSQL_PASSWORD`，再启动服务。

**AI 请求失败。** 确认私聊有消息、API Key 有效、电脑能访问配置的模型接口；AI 请求失败不会停止聊天服务器。

**如何停止服务。** 在每个服务窗口按 `Ctrl+C`，然后运行 `docker compose down` 停止数据库和 Redis 容器；数据卷会保留。`docker compose down --volumes` 会永久删除本机演示数据库和 Redis 状态，只在明确要重置数据时使用。

## 说明入口

- [Windows 从源码构建教程](build-from-source-windows.md)
- [阶段七：多节点分布式出口](handoff/stage-07-concurrency-exit.md)
- [阶段八：AI 私聊辅助出口](handoff/stage-08-private-chat-assistant-exit.md)
- [Qt 客户端说明](../client/UUchat/README.md)


