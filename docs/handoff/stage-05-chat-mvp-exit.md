# 阶段五：注册、登录和聊天 MVP 出口记录

日期：2026 年 11 月 10 日。阶段分支：`stage/05-chat-mvp`。业务版本：`784c132`。

状态：`completed`。用户于 2026 年 11 月 10 日要求验收阶段五，本次阶段整体验收通过，收尾提交按阶段流程合入 `main`。验收基于 `146d54b`，业务代码仍为 `784c132`；本次未修改业务代码，也未启动阶段六。

本阶段形成的 MVP 是：账号密码注册、登录签发 Token、ChatServer 认证与身份绑定、双 Qt 客户端在线私聊、MySQL 保存消息、离线收件补读。验证码不参与这条链路。MySQL 基础按用户决定提前到本阶段，阶段六从已有用户表和消息表继续扩展。

## 1. 当前实现与依赖

| 模块 | 当前职责与状态 |
|---|---|
| GateServer | 单线程 Asio/Beast HTTP 网关；注册和登录访问 MySQL；登录签发 Redis Token；默认 HTTP 端口 `8080`，当前监听 IPv4 通配地址 |
| UserStore | MySQL 保存账号和密码派生材料；数据库分配稳定用户 ID；用户名唯一且区分大小写 |
| 密码存储 | Windows CNG 实现 PBKDF2-HMAC-SHA256；16 字节随机盐、32 字节派生值、600000 次迭代；不保存明文密码 |
| TokenStore | GateServer 和 ChatServer 各自持有 Redis 客户端；32 字节系统随机数编码成 64 字符 Token，TTL 为 `3600` 秒 |
| ChatServer | TCP/ILV 服务，默认 `127.0.0.1:14514`；2 个 I/O worker 和 1 个逻辑 worker；保留阶段四的解码、队列与退出模型 |
| MessageDispatcher | 借用 TokenStore 与 MessageStore；每次接收请求和身份副本，在单个逻辑线程执行认证、保存和查询 |
| MessageStore | 每个 ChatServer 一条同步 MySQL 连接；保存消息，按认证接收方与消息 ID 游标读取 |
| 在线路由 | `sessions_` 按 UUID 持有 Session；`online_sessions_` 将用户 ID 映射到多个 Session UUID；在 Server strand 访问 |
| Session | 连接身份、请求队列、发送队列在各自 strand 内访问；认证先登记在线索引，再发送成功响应 |
| Qt 客户端 | 登录后进入浅色三栏聊天窗口；收发文本、草稿、未读提示、收件补读，以及本地搜索、联系人备注和偏好设置 |
| 保留的验证码模块 | 已有 gRPC 代码与 HTTP 接口继续保留并冻结扩展；注册、登录和聊天不要求运行 VarifyGrpcServer |

当前本机 MySQL 是 `.work/deps/mysql-8.4.7-winx64/` 下的开发实例，使用 `127.0.0.1:3306`、数据库 `uuchat` 和应用账号 `uuchat_dev`。Redis 使用本机 `127.0.0.1:6379`。两个业务服务都需要环境变量 `UUCHAT_MYSQL_PASSWORD`。

服务端使用 MSVC、C++20、`Visual Studio 18 2026` 生成器；Boost 头文件与 MySQL 库使用当前 1.91.0 环境。MySQL 及其 OpenSSL、Redis++ 等依赖来自 `D:/cppsoft/vcpkg/installed/x64-windows/`。Qt 客户端沿用现有 Qt 6.11.0 MinGW Kit，不能据此把服务端改用 MinGW。

GateServer 仍链接保留的 `GateVarifyRpc.dll`，所以构建仍需要已有 gRPC/protoc 环境、运行时仍需保留构建输出中的 DLL；不要求运行验证码服务，不等于已移除该构建依赖。

## 2. 应当能够复述的主流程

```text
注册：Qt / HTTP 请求
  → GateServer /register
  → UserStore 生成盐并派生密码 → INSERT users → 返回数据库用户 ID

登录：Qt / HTTP 请求
  → GateServer /login
  → UserStore 查账号并用原盐校验密码
  → TokenStore 写 Redis → 返回 user_id、token、expires_in

聊天认证：Qt 建立 TCP 长连接 → 2011
  → Session 请求队列 → 逻辑线程 / MessageDispatcher
  → Redis 校验 Token → Session strand 绑定 user_id
  → Server strand 登记在线 UUID → Session 发送队列返回 2012

发送：Qt 2021 → 发送方 Session → 逻辑线程 / MessageDispatcher
  → MessageStore INSERT messages
      ├─ 2022 → 发送方 Session 发送队列 → Qt 显示“已保存”
      └─ Server strand 查接收方全部在线 UUID
           → 各接收方 Session strand / 发送队列 → Qt 收到 2023

补读：Qt 认证后初始化页面 → 2031
  → 服务端按 Session 身份查询收件消息 → 2032
  → Qt 按发送方归档、按消息 ID 有序去重
  → 提交本页游标，has_more=true 时继续下一页
```

用户 ID、Session UUID、Token 和消息 ID 各有用途：用户 ID 是账号身份，UUID 是一条连接的标识，Token 是认证凭据，消息 ID 是数据库记录与客户端去重的依据。关闭一条 Session 只移除对应 UUID，不会删除同一账号的其他连接。

Server 拥有存储、分发器和 Session 所有权表，分发器借用服务对象，不保存某条连接的身份。Session 用异步任务里的 `shared_ptr self` 保活；逻辑任务按值携带请求和身份，结果投回 Session strand 后再更新连接状态。保存成功后的在线投递独立提交给 Server，不依赖发送方当时仍在线。

源码入口为 `server/GateServer/src/LogicSystem.cpp`、`server/GateServer/src/UserStore.cpp`、`server/common/auth/TokenStore.cpp`，以及 `server/ChatServer/src/Session.cpp`、`MessageDispatcher.cpp`、`MessageStore.cpp` 和 `Server.cpp`。正式教学讲解继续使用[阶段五单元目录](../lessons/stage-05/)，本记录不替代逐处源码讲解。

## 3. 当前接口与存储契约

HTTP 注册最小输入为 `{"username":"alice","password":"alice-password-123"}`，邮箱选填。账号为 3 至 32 位 ASCII 字母、数字或下划线，密码按 UTF-8 计为 8 至 128 字节。成功返回 HTTP `201` 和 `user_id`，不同时签发 Token；重复用户名为 `409 / 1008`。

登录使用相同账号密码字段，成功返回 `user_id`、`username`、`token` 和 `expires_in`。账号不存在和密码错误统一为 `401 / 1010`；账号或认证存储故障使用 `503 / 1004`。HTTP 错误码与 TCP 错误码属于不同接口，不按相同数字推断含义。

TCP 帧仍使用大端 uint16 消息类型、uint16 帧体长度和 UTF-8 JSON，帧头 4 字节，帧体为 1 至 1024 字节。

| 请求或通知 | 当前字段与意义 |
|---|---|
| `2011 → 2012` | 请求 `user_id/token`；成功响应含 `error:0` 和 `user_id`；连接随后绑定该身份 |
| `2001 → 2002` | 保留的认证后文本回显 |
| `2021 → 2022` | 请求 `recipient_id/text`；发送方取 Session 身份；保存成功返回 `message_id` |
| `2023` | 接收方在线推送，含 `message_id/sender_id/text`；没有 `error` 字段 |
| `2031 → 2032` | 请求 `after_message_id/limit`；响应含 `messages/next_message_id/has_more`；每条消息含 ID、发送方、正文和 `created_at` |
| `2099` | 业务拒绝，含 `error/msg/request_id`；`request_id` 是请求类型，不是请求序列号 |

收件查询只读取当前认证账号收到的消息，`after_message_id` 为非负 int64，`limit` 为 1 至 20。服务端同时按条数和帧体字节数截页；空页保留游标，非空页游标取最后真正返回的消息。查询不删除消息，不标记送达或已读。保存前会检查单条消息能否装进读取响应，不能用“输入不足 1024 字节”代替输出大小检查。

TCP 主要失败含义为：`1005` 未认证、`1006` 凭据无效、`1007` 已认证后再次认证、`1008` 认证存储故障、`1009` 消息存储故障、`1010` 接收方不存在；非法帧走连接关闭，普通业务拒绝通常保留连接。

建表文件为 [001_users.sql](../../server/common/mysql/schema/001_users.sql) 和 [002_messages.sql](../../server/common/mysql/schema/002_messages.sql)。用户 ID 和消息 ID 均由 MySQL 分配，不保证连续；`messages` 对收发双方建立外键，并有 `(recipient_id, id)` 和 `(sender_id, id)` 索引。客户端不从 Session UUID 推导这些 ID。

## 4. 构建与本机启动

以下命令从 `D:/cppsoft/codex/ChatGPT/UUchat` 执行，使用已经准备好的本机依赖、数据库与凭据。换机准备 MySQL 实例及应用权限见[单元 6](../lessons/stage-05/unit-06-mysql-foundation.md)，账号接入见[单元 7](../lessons/stage-05/unit-07-mysql-user-store.md)，消息表见[单元 8](../lessons/stage-05/unit-08-message-persistence.md)。本轮没有验证空白机器安装。

已有服务器构建目录直接构建：

```powershell
cmake --build .work/build/GateServer-mysql-msvc --config Release --target GateServer --parallel 4
cmake --build .work/build/ChatServer-mysql-msvc --config Release --target ChatServer --parallel 4
```

需要首次生成这些构建目录时，按现有环境配置：

```powershell
cmake -S server/GateServer -B .work/build/GateServer-mysql-msvc `
  -G "Visual Studio 18 2026" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE=D:/cppsoft/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake -S server/ChatServer -B .work/build/ChatServer-mysql-msvc `
  -G "Visual Studio 18 2026" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE=D:/cppsoft/vcpkg/scripts/buildsystems/vcpkg.cmake
```

本轮复用 CMake 缓存，没有重新运行以上首次配置命令。Boost、JSON、gRPC 等路径仍可通过工程中的 `UUCHAT_*` 缓存变量调整。

Qt 已有目录的构建命令为：

```powershell
$env:Path = 'D:\Qt\Tools\mingw1310_64\bin;D:\Qt\6.11.0\mingw_64\bin;' + $env:Path
cmake --build .work/client-build --parallel 4
```

本机 Redis 使用已有 Windows `Redis` 服务；如果它已经运行，不重复启动或更改配置。MySQL 已运行时同样不要再开一个实例；尚未运行时可启动已初始化的数据目录：

```powershell
$project = (Get-Location).Path.Replace('\', '/')
Start-Process -FilePath "$project/.work/deps/mysql-8.4.7-winx64/bin/mysqld.exe" `
  -ArgumentList "--defaults-file=$project/.work/mysql-dev/my.ini" `
  -WindowStyle Hidden
```

然后在两个 PowerShell 终端中分别加载应用密码并启动业务服务：

```powershell
$credentials = Get-Content .work/mysql-dev/credentials.json | ConvertFrom-Json
$env:UUCHAT_MYSQL_PASSWORD = $credentials.app_password

# 第一个终端：
& .work/build/GateServer-mysql-msvc/Release/GateServer.exe 8080

# 第二个终端重新加载上面的环境变量后：
& .work/build/ChatServer-mysql-msvc/Release/ChatServer.exe 14514
```

最后在已有 Qt PATH 环境的终端启动两个客户端：

```powershell
Start-Process -FilePath .work/client-build/UUchat.exe
Start-Process -FilePath .work/client-build/UUchat.exe
```

程序旁的 `config.ini` 分别配置 HTTP 和 TCP 地址，当前默认对应 `localhost:8080` 和 `127.0.0.1:14514`。保留可执行文件旁的运行时 DLL，不单独移动 EXE。私聊在会话栏右上角 `+` 中输入对方用户 ID；Enter / Ctrl+Enter 可在设置中选择，Shift+Enter 换行。当前界面说明见[客户端 README](../../client/UUchat/README.md)。

业务服务在各自终端按 Ctrl+C 正常退出。若 MySQL 是本次手工启动、且其他工作已不需要它，使用以下命令正常关闭：

```powershell
& .work/deps/mysql-8.4.7-winx64/bin/mysqladmin.exe `
  "--defaults-extra-file=$project/.work/mysql-dev/admin.cnf" shutdown
```

## 5. 本轮串联结果与已有证据

阶段收尾（`fdbf1a1`）没有修改业务代码。GateServer、ChatServer 均以现有 MSVC x64 Release 工程实际构建成功。正式 Qt 可执行文件复用单元 12 的成功构建；当时另将观察程序与当前真实客户端源码重新构建，用两个独立 Qt 进程在 offscreen 模式连接真实业务服务、Redis 和 MySQL。

串联演示实际通过：HTTP 注册两个无邮箱、无验证码账号，Qt 分别完成 HTTP 登录、TCP 认证和空收件查询；在线双向发送中文、换行及普通文本，保存确认与推送 ID 一致；接收方退出后另保存 2 条消息；重启 GateServer、ChatServer，再启动新的 Qt 进程，原账号和用户 ID 不变，4 条消息仍在 MySQL 中，双方各自恢复应有的收件消息且有序无重复。带活跃连接时 Ctrl+C 退出成功，客户端禁用发送和补读，所有测试业务服务及 Qt 进程退出码为 `0`。截图已检查，临时账号、消息和 Token 已清理，Redis 批次及原有服务运行状态已恢复。

阶段收尾中间结果保存在 `.work/stage05-exit/`。本次阶段验收重新构建 MSVC GateServer、ChatServer、正式 Qt 客户端与使用真实客户端源码的观察程序，并用 2 个独立 Qt 进程复验上述注册、登录认证、在线互聊、离线保存、重启后恢复及正常退出主链路，全部通过；临时账号、消息与 Token 已清理，Redis 批次及原有 Redis/MySQL 运行状态已恢复。本次结果保存在 `.work/stage05-acceptance/`，两次验收的脚本和日志均不提交。

以下此前单元结果只复用记录，不记成本次重新执行：

| 已有验证 | 对应范围 |
|---|---|
| 单元 2 | Token 与用户配对、过期和 Redis 命令故障映射；单元 7 后账号存储已由内存改成 MySQL，旧的内存账号重置现象不再代表当前行为 |
| 单元 7 | 账号重启保留、重复注册、错密码、MySQL 断连响应、缺少数据库密码时启动失败 |
| 单元 9 | 收件身份过滤、消息 ID 游标、条数和 1024 字节分页、存储故障 |
| 单元 10 | 接收方多连接推送、关闭一条后其他连接继续接收、离线保存后查询、数据库失败不推送 |
| 单元 11 | 双 Qt 在线互聊、业务错误后保留草稿并重试、页面导航、本地搜索、备注和偏好设置 |
| 单元 12 | 8 条离线消息分 3 页与先到的 2 条实时推送合并，游标、去重、顺序、未读数、摘要、读取错误回包重试与重新登录 |

本轮未重跑冻结的验证码链路、全部协议测试、压力测试或故障穷举；本记录也不据此宣称吞吐、延迟或所有并发路径已经验证。

## 6. 保留的取舍与未完成范围

Token 批次在每次 GateServer 启动时轮换，即使账号现在已经持久化，旧 Token 也不能用于新认证。已绑定的 ChatServer 连接不因 Token 到期或批次变更自动下线；现阶段只在认证时检查，不做持续撤销。当前只支持单个 GateServer 的这套批次策略。

数据库使用每服务一条同步连接。GateServer 在自己的单线程事件循环执行账号查询与密码派生，ChatServer 在单个逻辑线程串行访问消息存储；没有连接池、自动重连或并行查询。补读失败后的按钮只负责重新提交请求，不代表断开的数据库连接已经恢复。MySQL 连接要求 TLS，但没有配置 CA 身份验证；客户端到业务服务使用现有 HTTP/TCP，本阶段只作本机开发演示。

Qt 每次登录清空临时消息并从 `0` 补读所有收件消息，尚无本地缓存、持久化游标、自动重连或大量历史的虚拟列表。自己以前发出的消息不会被收件查询恢复；同一次登录手工清空本地展示后，继续补读也不会重新读取游标之前的记录。列表时间仍是本地装入最新消息的时间，数据库 `created_at` 尚未用于界面显示。

`2022` 是保存确认，`2023` 是一次在线推送，没有送达确认、后台重试、已读回执或发送请求幂等键。连接中断时，在途发送结果可能未知，不能承诺重发不产生重复记录。客户端仍一次等待一个发送结果；实时推送与补读之间按已保存消息 ID 去重。

联系人备注、本地搜索、字号和快捷键已可使用；好友关系、服务器用户搜索、群聊、附件上传和完整双向聊天记录仍未接入。任何已知用户 ID 之间的私聊当前不要求好友关系，UI 入口不等于服务端业务已存在。

正常退出已验证；I/O worker 异常退出时 signal_set 等待可能阻止剩余线程自然结束的阶段四已知限制尚未修复。请求和发送队列没有容量上限，没有心跳、超时踢出、生产部署或 Linux 验证。本阶段未修改这些边界。

## 7. 阶段六入口

阶段五本次验收通过，收尾提交按阶段流程合入 `main`，保留阶段分支；本次停在阶段五结束处。阶段六由用户另行启动，第一个建议单元为“按私聊会话分页查询双向聊天记录”：以当前 Session 身份和对方用户 ID 读取双方已有消息，明确向更早消息翻页的游标、条数与字节限制，再接入 Qt 的聊天记录入口。

新查询不得复用当前收件游标冒充双向历史，也不先引入新的存储、会话表或数据库连接池。后续好友、会话和聊天记录功能在本阶段已有 MySQL 基础上逐单元推进。
