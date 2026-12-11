# UUchat GateServer

GateServer 使用 Boost.Asio、Boost.Beast 和 nlohmann/json，提供单线程 HTTP 网关。`Server` 监听，`HttpConnection` 完成一次请求和响应，`LogicSystem` 路由业务，并通过 `UserStore` 访问 MySQL 账号表。

运行期间 MySQL 连接发生致命错误时，当前账号请求返回 503；后续注册或登录在访问账号存储时尝试重新连接并重建预处理语句，不重放失败请求。启动时数据库仍须可用，同步重连会占用 GateServer 的单个 I/O 线程。详见[阶段七单元 7](../../docs/lessons/stage-07/unit-07-gateserver-mysql-recovery.md)。

阶段五统一的服务依赖、构建启动、聊天主流程与实际验证见[阶段五出口记录](../../docs/handoff/stage-05-chat-mvp-exit.md)。下文继续说明 GateServer 自身接口。

2026 年 11 月 8 日的当前实现：

| 接口 | 作用 |
|---|---|
| `GET /health` | 健康检查 |
| `POST /register` | 账号密码注册，邮箱选填，不要求验证码 |
| `POST /login` | 校验账号密码，将随机 Token 写入 Redis 后返回凭据 |
| `POST /get_varifycode` | 保留的验证码接口，通过 gRPC 调用 VarifyGrpcServer |
| `POST /verify_varifycode` | 保留的验证码校验接口 |

当前 GateServer 启动需要本机 `127.0.0.1:3306` 的 MySQL 和 `127.0.0.1:6379` 的 Redis。MySQL 保存账号，Redis 保存登录凭据；启动时存储不可用会直接失败。注册、登录及 ChatServer 认证不需要启动 VarifyGrpcServer。验证码接口仍需要 VarifyGrpcServer 和 Redis，已有验证码代码保留并冻结扩展，验证码不再是聊天 MVP 的前置条件。

## 构建

服务器使用 MSVC、C++20 和匹配的 Visual Studio CMake 生成器。在项目根目录首次配置：

```powershell
cmake -S server/GateServer -B .work/build/GateServer-mysql-msvc `
  -G "Visual Studio 18 2026" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE=D:/cppsoft/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build .work/build/GateServer-mysql-msvc --config Release --target GateServer --parallel 4
```

已有上述目录直接执行 build 即可。Boost、JSON、gRPC、protoc 路径由 CMake 中的 `UUCHAT_*` 缓存变量指定；生成的 protobuf 文件位于 `.work/generated/GateServer/`。MySQL 库位于 `server/common/mysql/`，使用 Boost.MySQL 1.91.0 和 vcpkg 的 OpenSSL；原有 gRPC/BoringSSL 隔离在 `GateVarifyRpc.dll` 中。共享认证库位于 `server/common/auth/`，继续使用已有 Redis++。构建会复制运行时依赖，运行时保留 EXE 同目录的 DLL。密码派生和 Token 随机生成使用 Windows CNG，链接系统库 bcrypt；它与 bcrypt 密码算法不是同一概念。

Qt 客户端仍使用其原有 Qt Kit 单独构建，服务器不使用 MinGW。

## 运行和注册

```powershell
# 先按单元 6 准备并启动本机 MySQL，保留已经运行的 Redis。
# 只在当前 PowerShell 中载入本地应用密码，不输出凭据。
$credentials = Get-Content .work/mysql-dev/credentials.json | ConvertFrom-Json
$env:UUCHAT_MYSQL_PASSWORD = $credentials.app_password
try {
    ./.work/build/GateServer-mysql-msvc/Release/GateServer.exe 8080
} finally {
    Remove-Item Env:UUCHAT_MYSQL_PASSWORD
}
```

MySQL 数据库、应用账号和表的准备步骤见[单元 6](../../docs/lessons/stage-05/unit-06-mysql-foundation.md)。当前默认连接 `uuchat_dev@127.0.0.1:3306` 的 `uuchat` 库；密码缺失或连接失败时不会进入服务循环。

HTTP 默认端口 `8080`，启动参数可以替换端口。Qt 从可执行文件旁的 `config.ini` 读取网关地址，默认 `localhost:8080`；服务器端口仍通过命令行传入。

GateServer 同时从可执行文件旁的 `config.ini` 读取 ChatServer 节点。`ChatServers.count` 表示连续编号的节点数，每个 `[ChatServerN]` 配置一个客户端可达的 host 和 port：

```ini
[ChatServers]
count = 2

[ChatServer1]
host = 192.168.1.10
port = 14514

[ChatServer2]
host = 192.168.1.11
port = 14514
```

每次成功登录都会在节点列表中轮流选择一个，并在 HTTP 响应的 `chat_server` 对象中返回地址；登录失败不会推进选择位置。这里按请求次数轮转，不探测服务是否健康，也不按活动连接数动态均衡。没有 `ChatServers.count` 的旧配置不会附加路由对象，Qt 继续使用自己配置的 `[ChatServer]` 地址。GateServer 与 Qt 需要配套更新，旧 Qt 会忽略登录返回的路由地址。

注册请求示例：

```json
{"username":"demo_user","password":"demo-pass-123"}
```

账号为 3 至 32 位 ASCII 英文字母、数字或下划线，区分大小写；密码为 8 至 128 个 UTF-8 字节，不修剪或截断。`email` 可省略或为空，非空时检查最小格式。

成功返回 HTTP `201`：

```json
{"error":0,"msg":"registered","user_id":10001,"username":"demo_user"}
```

重复账号返回 `409 / 1008`；非法 JSON 为 `400 / 1001`；字段、账号或密码不符合规则为 `400 / 1007`；非空邮箱非法为 `400 / 1002`。客户端错误以 JSON 中的 `error/msg` 解释，HTTP 400/409 不应直接丢掉响应体。

账号由 `UserStore` 写入 MySQL 的 `users` 表，ID 由数据库自增列分配，初始范围从 `10001` 开始，但不保证连续；示例 ID 只作说明，以实际响应为准。密码以独立的 16 字节随机盐、600,000 次 PBKDF2-HMAC-SHA256 和 32 字节派生值保存；明文密码不写入账号表、日志或回包。成功注册的账号和 ID 在 GateServer 重启后仍保留，旧版本内存账号不会自动迁移。

注册成功不等于登录。密码派生与数据库操作同步运行在网关 I/O 线程；本单元使用一条连接，没有连接池或自动重连。运行中数据库连接失败时，注册和登录返回 `503 / 1004`，恢复 MySQL 后需重启 GateServer。

## 登录与 TCP 认证

`POST /login` 使用与注册一致的账号、密码规则，请求体为：

```json
{"username":"demo_user","password":"demo-pass-123"}
```

成功返回 HTTP `200`，包含 `error: 0`、`msg: "logged in"`、`user_id`、`username`、`token` 和 `expires_in: 3600`；配置了 ChatServer 节点时还包含 `chat_server: {"host": ..., "port": ...}`。Token 是 32 个随机字节编码得到的 64 字符十六进制字符串；服务器将它与账号批次、用户 ID 一起写入 Redis，写入成功才返回。多次登录各自签发有效 Token，不使之前的 Token 失效。

非法 JSON 为 `400 / 1001`；字段或格式错误为 `400 / 1009`；账号不存在与密码错误均为 `401 / 1010`；MySQL 或登录时 Redis 操作失败为 `503 / 1004`。密码和完整 Token 不写入日志。

客户端随后连接 GateServer 返回的 ChatServer 地址；未配置节点时使用 Qt 可执行文件旁 `[ChatServer]` 的地址。连接后仍发送 ILV 消息 `2011`，正文为登录返回的 `user_id/token`；认证成功收到 `2012`，才可发送业务请求。旧开发凭据已移除。Qt 已接入这条路径，认证后显示用户 ID 并自动验证回显；尚未实现用户间转发。

GateServer 每次启动仍切换 Redis 中的凭据批次，要求重启后重新登录；账号持久化不改变该策略。此设计目前只支持单个 GateServer，且不会自动撤销已认证 Session；若手工清空数据库或重新初始化演示账号，应同时重启 ChatServer，关闭旧连接。

## 验证记录

单元 1 的 MSVC Release、Qt 构建、13 个 HTTP 响应检查、实际 Qt 注册流程及密码派生对照已通过，见 [阶段五单元 1](../../docs/lessons/stage-05/unit-01-account-registration.md)。这些是注册单元的历史结果。

单元 2 的 GateServer、ChatServer 均由 MSVC Release 构建成功，26 个 HTTP/TCP 响应检查通过，包括两个用户认证、错误凭据、过期、Redis 命令错误及 GateServer 重启后的旧凭据拒绝；正常退出码均为 `0`。该单元没有重构建 Qt，也未直接触发登录接口的 Redis 不可用分支，见 [阶段五单元 2](../../docs/lessons/stage-05/unit-02-login-token-authentication.md)。

单元 3 沿用上述 MSVC 服务端，客户端构建和实际 Qt 窗口的登录认证流程验证通过，见 [阶段五单元 3](../../docs/lessons/stage-05/unit-03-qt-login-tcp-authentication.md)，当前待用户验收。

阶段三的 Redis/gRPC 验收见 [阶段三出口](../../docs/handoff/stage-03-redis-grpc-exit.md)，ChatServer 原有协议与开发认证的历史边界见 [阶段四出口](../../docs/handoff/stage-04-asio-tcp-exit.md)；真实登录凭据的当前行为以单元 2 和实际代码为准。

单元 7 已通过 MSVC 构建、真实 HTTP 注册和重启后登录、数据库稳定 ID、重复账号拒绝、新 Token 的 TCP 认证及数据库断连后的 503 响应验证，待用户验收。源码讲解和当前限制见[阶段五单元 7](../../docs/lessons/stage-05/unit-07-mysql-user-store.md)。本次没有重构建或操作 Qt 窗口。
