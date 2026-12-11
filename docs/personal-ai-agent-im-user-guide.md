# Personal AI Agent 辅助多节点分布式 IM 即时通讯数据平台

## 给使用者的话

这份教程面向第一次接触本项目的使用者，带你从启动本地依赖开始，登录演示账号、观察多节点私聊，再使用大模型整理对话。项目名中的 **Personal AI Agent** 是产品定位；当前代码提供的是受用户控制的私聊辅助能力，包括对话摘要、待办提取和回复草稿。它会读取你确认过的私聊文本并请求外部模型，不会自行操作聊天账号、自动发送消息或调用其他工具。

本项目由多个本机服务和一个 Qt 桌面客户端组成。服务端和客户端需要在同一台 Windows 电脑或能互相访问的局域网环境中运行。本教程的命令按项目当前 Windows 开发目录编写；拿到独立客户端目录的使用者可以直接运行客户端，但还需要一套已启动并可访问的服务端。

## 1. 先认识项目由什么组成

```text
Qt 桌面客户端
  ├─ HTTP 注册/登录 ───────────────> GateServer
  │                                  ├─ MySQL：账号
  │                                  ├─ Redis：登录 Token
  │                                  └─ gRPC ──> StatusServer
  │                                                └─ Redis：节点与在线 Session 目录
  ├─ TCP 长连接 / ILV 消息 ────────> ChatServer 1、2、3
  │                                  ├─ MySQL：好友、聊天记录
  │                                  └─ Redis Pub/Sub：跨 ChatServer 定向转发
  └─ HTTPS 模型请求 ───────────────> DeepSeek Chat Completions
```

GateServer 是登录入口。客户端先通过 HTTP 登录，GateServer 校验账号后向 StatusServer 查询可用 ChatServer，将选中的地址和 Token 返回客户端。客户端再连接该 ChatServer，并在 TCP 连接上完成 Token 认证。

每个 ChatServer 负责自己的 TCP 会话和连接状态。StatusServer 通过 Redis 目录记录 ChatServer 节点及用户 Session 所在位置。收件人在线时，消息在发送方所在节点保存后，根据收件人的位置在本机投递，或通过 Redis Pub/Sub 发给目标 ChatServer。MySQL 保存账号、好友关系和消息，Redis 保存 Token、在线位置租约及服务间转发通道。

大模型请求是另一条独立链路：Qt 客户端把用户检查过的最近私聊文本直接发给 DeepSeek 官方 HTTPS 接口。该请求不经过 GateServer、StatusServer 或 ChatServer，也不会写入 UUchat 的聊天记录。模型生成内容由用户检查，回复草稿只有在用户确认并手动发送后才进入聊天链路。

## 2. 展示前准备

建议先准备 Windows 电脑、项目服务器工作区、Qt 客户端目录、演示账号资料和 DeepSeek API Key。演示账号密码应通过单独的私密文件交给使用者，不要写进公开教程、GitHub 仓库、截图或演示视频。API Key 由使用者在客户端第一次调用 AI 功能时输入；客户端不会把它保存到配置文件。

当前项目工作区默认是：

```text
D:\cppsoft\codex\ChatGPT\UUchat
```

服务端可执行文件已构建在 `.work` 目录中。项目准备的客户端交付目录中含 Qt 运行库，完整保留该目录及其子目录后运行 `UUchat.exe`。如果使用项目内的客户端构建产物，则运行 `.work\client-build\UUchat.exe`。第一次在新电脑部署时，必须先准备对应的服务端依赖并构建服务器；构建目录、MySQL 开发数据库和本机凭据文件属于当前开发环境，不包含在独立 Qt 客户端目录中。

本机服务使用以下端口：

| 服务 | 端口 | 用途 |
|---|---:|---|
| Redis | 6379 | Token、节点与 Session 目录、跨节点消息通道 |
| MySQL | 3306 | 账号、好友关系、消息记录 |
| StatusServer | 50052 | 服务节点与在线 Session 位置目录 |
| ChatServer 1–3 | 14514、14515、14516 | 客户端 TCP 长连接 |
| GateServer | 8080 | 客户端 HTTP 注册和登录 |

验证码服务 VarifyGrpcServer 不属于注册、登录和聊天演示的前置条件，不需要启动。

## 3. 按顺序启动服务端

打开 6 个 PowerShell 窗口。每个窗口都先进入项目根目录，并在服务运行期间保持窗口打开；客户端另开窗口运行。若某个端口已经被本项目的服务监听，就不要重复启动该服务。

### 第 1 个窗口：启动 MySQL

```powershell
cd D:\cppsoft\codex\ChatGPT\UUchat
.\.work\deps\mysql-8.4.7-winx64\bin\mysqld.exe --defaults-file=.\.work\mysql-dev\my.ini
```

MySQL 使用项目工作区中的开发数据库文件；不要删除 `.work\mysql-dev\data`，否则本机演示账号、好友和聊天数据会丢失。

### 第 2 个窗口：启动 StatusServer

```powershell
cd D:\cppsoft\codex\ChatGPT\UUchat
.\.work\build\StatusServer\Release\StatusServer.exe 127.0.0.1:50052
```

StatusServer 启动时会连接 Redis。它必须先于 ChatServer 和 GateServer 启动。

### 第 3 至第 5 个窗口：启动 3 个 ChatServer

每个窗口都读取本机 MySQL 应用密码到当前 PowerShell 环境，然后启动一个不同端口的 ChatServer。不要把密码复制到教程或聊天消息里。

ChatServer 1：

```powershell
cd D:\cppsoft\codex\ChatGPT\UUchat
$credentials = Get-Content .\.work/mysql-dev/credentials.json | ConvertFrom-Json
$env:UUCHAT_MYSQL_PASSWORD = $credentials.app_password
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe 14514 2 127.0.0.1:50052
```

ChatServer 2 将最后一行端口改为 `14515`：

```powershell
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe 14515 2 127.0.0.1:50052
```

ChatServer 3 将端口改为 `14516`：

```powershell
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe 14516 2 127.0.0.1:50052
```

参数依次是监听端口、逻辑资源组数量、StatusServer 地址。三个 ChatServer 使用同一个可执行文件，但进程和监听端口不同；启动日志中的实例 UUID 不同，表示它们是 3 个独立运行实例。

### 第 6 个窗口：启动 GateServer

```powershell
cd D:\cppsoft\codex\ChatGPT\UUchat
$credentials = Get-Content .\.work/mysql-dev/credentials.json | ConvertFrom-Json
$env:UUCHAT_MYSQL_PASSWORD = $credentials.app_password
.\.work\build\GateServer-mysql-msvc\Release\GateServer.exe 8080
```

GateServer 通过程序旁的 `config.ini` 连接 `127.0.0.1:50052` 的 StatusServer。启动后可在另一个 PowerShell 窗口确认网关：

```powershell
Invoke-RestMethod http://127.0.0.1:8080/health
```

正常响应包含 `error: 0` 和 `msg: ok`。

全部服务的启动关系是：

```text
Redis + MySQL
      ↓
StatusServer
      ↓
ChatServer 1、ChatServer 2、ChatServer 3
      ↓
GateServer
      ↓
Qt 客户端
```

如果使用独立服务端打包目录，请保留每个程序旁边的 DLL、配置文件及其他运行依赖，不能只复制 `.exe`。项目当前验证的是 Windows 同机多进程演示；跨机器或 Linux 部署需要另行配置网络地址、防火墙、依赖和安全传输。

## 4. 打开客户端并登录演示账号

运行 `UUchat.exe`。如果使用独立交付目录，请不要把其中的 Qt DLL 子目录拆开。使用单独交付的演示账号资料登录管理员账号 `liu_admin`，再打开已有演示会话 `demo_alice`。该私聊已准备 5 条中文消息，可直接用于 AI 辅助演示。

需要展示真实双向聊天时，打开第二个客户端窗口，使用 `demo_alice` 或其他演示好友账号登录。登录后进入管理员与该账号之间的私聊，发送一条新消息并观察两边窗口。当前系统会保存消息，并同步到同一用户的在线会话；私聊双方无需先重新注册。

登录返回的 ChatServer 由 StatusServer 在有效节点中轮询选择。为了在现场明确展示两个账号位于不同 ChatServer，可以让它们连续登录，并在服务端窗口查看连接日志与实例 UUID。演示前如果已经有其他客户端登录，轮询位置会受这些登录请求影响；重新登录两个账号并观察各 ChatServer 窗口，确认该轮演示的连接确实落在不同实例。节点分配以实际登录结果为准，不能只根据启动了 3 个进程就声称两位用户一定跨节点。

## 5. 展示跨 ChatServer 私聊

先确认 3 个 ChatServer 都在运行，再让两个演示账号分别登录。服务端窗口会输出各自的实例 UUID、连接和会话日志。若两个客户端连接到不同端口对应的 ChatServer，就可以展示跨节点消息路径：

```text
发送方 Qt
  -> 发送方 ChatServer：保存消息到 MySQL
  -> StatusServer：查询收件人当前 Session 所在实例
  -> Redis Pub/Sub：向目标 ChatServer 的专属频道发布
  -> 目标 ChatServer：找到本机收件人 Session
  -> 收件方 Qt
```

消息正文和消息 ID 由 MySQL 保存；Redis Pub/Sub 负责在线实时通知。接收者离线时，消息仍可保存，之后客户端通过消息读取接口补读。实时 Pub/Sub 本身不提供可靠重投，因此演示时应分别说明“消息已持久化”和“在线实时通知”是两条不同路径。

如果想展示在线状态，可在一个客户端打开另一个用户的私聊，标题附近会显示在线状态。该状态来自跨 ChatServer Session 目录；目录查询失败时会显示未知，不能把未知解释为离线。

## 6. 展示 Personal AI Agent 私聊辅助

打开 `liu_admin` 与 `demo_alice` 的私聊，在聊天工具栏点击“AI 私聊辅助”，选择以下任一任务：

1. **总结私聊**：整理当前会话最近 20 条消息，生成主题和结论摘要。
2. **提取待办**：从对话中提取明确提到的行动事项。
3. **生成回复草稿**：根据上下文生成一段可编辑的回复建议。

第一次调用时，客户端会弹出 API Key 输入框。输入你自己的 DeepSeek API Key；密钥以密码形式显示，只保存在当前客户端进程内存中，关闭客户端后清除。模型接口配置在客户端目录 `config.ini` 的 `[LLM]` 项，当前默认是 DeepSeek 官方 Chat Completions 接口和 `deepseek-chat` 模型。

请求发出前，客户端会显示最近 20 条私聊文本。使用者可以检查、删减或修改内容，再决定是否继续；这一步很适合在展示时说明数据边界。摘要和待办作为结果展示。回复草稿还会经过一次确认，确认后只放入聊天输入框，仍由使用者检查并点击原有发送按钮。

AI 演示的数据流为：

```text
当前私聊消息
  -> 取最近 20 条并标记说话人
  -> 用户检查和编辑预览
  -> Qt 客户端异步 HTTPS 请求 DeepSeek
  -> 显示摘要、待办或回复草稿
  -> 用户决定是否把草稿放入输入框并发送
```

真实私聊文本会发送到第三方模型服务。演示时应使用准备好的非敏感样例消息；发送前删除不需要提供给模型的个人信息。模型可能误解上下文或生成错误内容，回复草稿应由用户检查。

## 7. 面向评审或面试官的 5 分钟讲解顺序

**第 1 分钟：说明项目定位。** “这是一个使用 C++20 和 Boost.Asio 实现服务端的多节点即时通信系统，客户端提供 Personal AI Agent 私聊辅助。服务端负责账号认证、长连接、消息持久化和跨节点路由；AI 用于理解当前私聊并生成用户可审核的建议。”

**第 2 分钟：展示系统拓扑。** 指出 GateServer、StatusServer、多个 ChatServer、MySQL 和 Redis。解释 GateServer 负责登录与节点分配，StatusServer 维护节点和 Session 位置，ChatServer 处理 TCP 会话和聊天业务。

**第 3 分钟：展示分布式消息。** 用两个账号登录并互发一条消息，指出双方所在 ChatServer。沿着“查询收件人位置—本机投递或 Redis 定向转发—目标 Session 写入队列”讲清消息路径，再说明 MySQL 保存消息，离线后可以读取。

**第 4 分钟：展示 AI 辅助。** 使用 Alice 的演示私聊调用摘要、待办或回复草稿。展示请求前可编辑的上下文和回复草稿的二次确认，说明模型请求从客户端直接发往 DeepSeek。

**第 5 分钟：讲设计边界。** 说明这是 Windows 同机多进程演示，3 节点路由与跨节点消息已经验证；AI 当前是面向私聊的摘要、待办和草稿辅助，不代表具备自主执行能力。Redis Pub/Sub 不保证可靠重投，当前演示也没有做压力容量结论。

## 8. 必须掌握的技术词汇

| 术语 | 在 UUchat 中的含义 |
|---|---|
| HTTP | 客户端向 GateServer 注册或登录时使用的请求协议 |
| TCP 长连接 | 客户端认证后与某个 ChatServer 保持的聊天连接 |
| ILV 帧 | ChatServer 使用的消息边界格式；包含消息类型、正文长度和 JSON 正文 |
| Token | GateServer 登录成功后签发的随机凭据，ChatServer 用它确认用户身份 |
| Session | ChatServer 上代表一条已认证客户端连接的服务端对象 |
| StatusServer | 提供共享节点目录和用户在线 Session 位置查询的 gRPC 服务 |
| 租约 | 带有效期的在线记录；服务定期续租，进程异常退出后记录会过期 |
| Redis Pub/Sub | ChatServer 之间按目标实例频道转发在线通知的机制 |
| MySQL | 保存账号、好友关系和聊天记录的关系型数据库 |
| 异步 HTTP | Qt 发出模型请求后继续响应界面操作，待网络完成后通过回调处理结果 |
| 最近 20 条上下文 | AI 请求前由客户端整理的当前私聊范围；不是完整账号历史 |

## 9. 常见问题

**客户端登录失败。** 确认 Redis、MySQL、StatusServer、至少一个 ChatServer 和 GateServer 都在运行；再确认客户端 `config.ini` 中 GateServer 地址为 `localhost:8080`，GateServer 的 `[StatusServer] address` 与 StatusServer 监听地址一致。

**登录成功但聊天连接失败。** 确认 GateServer 返回的 ChatServer 地址可从客户端访问，并检查相应端口 `14514`、`14515` 或 `14516` 是否有 ChatServer 监听。每次登录分配地址由 StatusServer 当前有效节点决定。

**启动 GateServer 或 ChatServer 时提示 MySQL 密码缺失。** 在启动该进程的 PowerShell 窗口重新读取 `.work\mysql-dev\credentials.json` 并设置 `UUCHAT_MYSQL_PASSWORD`，然后重启对应服务。不要在教程或公开截图中粘贴密码。

**AI 按钮不可用或请求失败。** 先打开一个有消息的私聊并确认聊天仍连接；首次使用从 AI 菜单触发并输入有效 API Key。检查电脑是否能访问 DeepSeek 官方接口，以及模型配置和账户额度是否有效。HTTP 模型请求失败不会影响已有聊天服务器。

**为什么演示账号或会话消失？** 演示数据保存在当前 MySQL 开发库和客户端缓存中。不要删除 `.work\mysql-dev\data`、客户端 `chat-cache` 或重建数据库。公开仓库不要包含演示账号密码、API Key、Token 或个人聊天内容。

## 10. 停止服务

展示结束后，分别切换到每个服务窗口按 `Ctrl+C`。先停止 GateServer 和 3 个 ChatServer，再停止 StatusServer；MySQL 和 Redis 按本机使用安排停止。正常退出时 ChatServer 会注销自己的节点和在线 Session。不要直接删除数据库目录来“清理”服务。

## 项目状态与说明入口

多节点分布式能力的架构、协议、已验证范围及已知限制见[阶段七出口记录](handoff/stage-07-concurrency-exit.md)。AI 私聊辅助的当前功能、接口边界和限制见[阶段八出口记录](handoff/stage-08-private-chat-assistant-exit.md)。Qt 客户端功能入口见[客户端说明](../client/UUchat/README.md)。

