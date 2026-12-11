# 阶段六：MySQL、好友和聊天记录出口记录

日期：2026 年 11 月 16 日。阶段分支：`stage/06-history-friends`。业务版本：`ac4a692`，基于已验收的阶段五 `main`（`2d2e730`）。

状态：`completed`。用户于 2026 年 11 月 16 日要求验收阶段六出口文档，本次核对文档、源码与已有记录，并重新构建和复验核心串联流程，通过阶段整体验收。验收基于 `08cd75f`，业务版本仍为 `ac4a692`；收尾提交按阶段流程合入 `main`，保留阶段分支。本次仅修改交接文档和协作记录，未开始阶段七。

阶段六在阶段五的账号、Token 和文本聊天基础上，完成双向历史、好友申请与处理、真实好友列表、用户精确搜索、可配置逻辑并发、客户端 SQLite 消息缓存，以及服务端最近会话恢复。阶段五出口是历史快照，其中“没有好友、搜索、双向历史、本地缓存或并行查询”等描述已由本记录更新，不倒改原验收事实。

## 1. 当前实现和对象所有权

| 模块 | 当前职责与资源 |
|---|---|
| GateServer | 单线程 Asio/Beast HTTP 注册登录，独占一条同步 MySQL 连接和自己的 Redis 客户端；密码派生、随机 Token 与启动轮换批次沿用阶段五 |
| ChatServer main | 拥有 `AsioThreadPool`、`LogicRouter` 和 `Server`；2 个 I/O worker，逻辑并发数由启动参数指定，默认 2 |
| LogicRouter | 拥有 N 个逻辑 worker 和 N 个独立 `LogicContext`，以原子计数轮询选择资源组；析构先 join 逻辑池，再销毁 Context |
| LogicContext | 每组拥有一个 strand、TokenStore、同步 MySQL 连接、MessageStore、FriendStore、UserDirectory 与 MessageDispatcher；本组业务串行，不同组可并行 |
| Server | 借用 Router，拥有监听器、Session 所有权表与在线索引；连接登记、在线登记、查找和移除都在 Server strand 内执行 |
| Session | 借用 Server 和一个 Router 引用；自己的 strand 管理解帧、身份、请求队列和发送队列；同连接只处理一条在途业务 |
| WriteTransaction | 借用本次业务的 MySQL 连接，控制事务、按用户 ID 升序锁账号行、提交或析构回滚；消息与申请写入在相关用户锁后分配 ID |
| Qt ChatConnection | UI 线程中的 TCP 连接与协议状态；收件、历史、申请、好友、搜索、最近会话各有对应在途状态或游标 |
| Qt ChatPage / LocalChatStore | 内存私聊按对方 ID 组织，消息按消息 ID 有序合并；页面拥有本账号 SQLite 连接，缓存已确认消息并恢复本设备会话 |
| Qt ContactsPage | 查询真实好友、展示双方申请与处理结果，统一本地备注和服务端用户名的显示优先级 |

Context 不与某条 OS 线程固定绑定，strand 保证同组资源串行执行；请求也不固定绑定某个 Context。Session 每次只把队首请求交给 Router，在结果回到自己的 strand 并应用后才推进下一条，因此不同 Session 可以并行，同一 Session 仍保持请求顺序。

源码入口为 `server/ChatServer/src/main.cpp`、`Session.cpp`、`LogicRouter.cpp`、`LogicContext.cpp`、`MessageDispatcher.cpp`、`MessageStore.cpp`、`FriendStore.cpp`、`UserDirectory.cpp`、`WriteTransaction.cpp` 与 `Server.cpp`。Qt 入口为 `logindialog.cpp`、`chatconnection.cpp`、`chatpage.cpp`、`localchatstore.cpp`、`mainwindow.cpp` 和 `workspacepages.cpp`。

## 2. 应当能够复述的执行流程

### 业务往返与在线投递

```text
Session strand
  → FrameDecoder 尾部接收、解出完整帧、入请求队列
  → 取队首，复制当前认证身份，Router.next() 轮询选组
  → post 到该 LogicContext strand
      → Dispatcher 校验业务并调用本组存储
      → 同步 Redis / MySQL 操作完成
      → 已提交业务的 PendingDelivery 投给 Server strand
      → 响应与身份变更 post 回 Session strand
  → 应用结果、响应入发送队列，再推进下一条请求

Server strand 接收 PendingDelivery
  → 查目标用户的全部在线 Session UUID
  → 各 Session strand → 发送队列 → Qt
```

Session 的异步任务用 `shared_ptr self` 保活，跨线程请求、身份和结果按值传递。业务往返携带底层 I/O executor 的 work guard，使正常退出时 I/O 不会先于在途结果返回而结束。Server 和 Router 由 main 保持存活，生命周期覆盖任务收尾。

保存后的投递动作在逻辑任务完成时独立交给 Server，即使发送方连接已停止，也不撤销已经提交的消息。接收人离线时没有在线目标，但 MySQL 记录仍存在；登录后的查询负责恢复。Session stop 只移除自身 UUID，对方账号或同账号其他连接不会被整体删除。

### 好友申请与关系事务

申请人来自 Session 身份，客户端只提供对方 ID 和验证消息。新申请持久化后向接收方在线连接推送；同方向重复提交复用原 ID、状态和正文，不重复通知。反方向申请独立，不自动接受。

处理申请时，服务端确认当前用户是接收人，在事务内按 ID 顺序锁双方账号，再锁定重读申请终态。同意会同时修改申请状态并保存一行排序后的用户对，拒绝只修改状态；两者在提交成功后才返回成功。重复相同处理返回原终态，相反动作返回冲突，只有实际首次改变终态才向双方全部在线连接广播。离线后仍可查询本人发出和收到的申请恢复终态。

这些账号行锁同时协调消息和申请的相关写入，使涉及同一用户的写入在分配 ID 和提交上有一致顺序，避免向前读取的游标跳过“后提交的小 ID”。没有共同用户的写入可以并行；热点账号仍会使相关事务串行，这是当前正确性设计的成本。

### 客户端恢复的 4 个数据来源

| 来源 | 解决的问题 | 进度与合并规则 |
|---|---|---|
| SQLite 本地缓存 | 同设备快速恢复已见过的双向消息和会话 | 登录初始化后先读取；不增加未读数，不推导网络游标 |
| 收件补读 `2031/2032` | 恢复本人收到的消息，包括离线期间的消息 | 新登录从 0 向后读取；成功整页才推进，全账号独立游标 |
| 双向历史 `2041/2042` | 取得某个对方的双方记录与更早消息 | 每个私聊独立向前游标，用户逐页加载，当前连接只等待一条历史响应 |
| 最近会话 `2111/2112` | 新设备、缓存丢失或另一连接发出消息后发现聊过的人 | 每个对方只返回最后消息，倒序自动分页，每次刷新从 0 开始，不代表完整历史 |

认证成功先初始化所有账号页面、装入备注、恢复本地消息，再启动最近会话、收件、申请和好友查询。最后消息、收件、推送、历史与发送确认均按服务端消息 ID 合并，旧页不会覆盖新摘要；SQLite 主键也按同一 ID 去重，保留首次缓存时间。

最近会话的用户名先交给联系人页，再按本地备注优先的规则更新聊天页；非好友会话不因查询而变成好友。列表置顶优先，其余按最新消息 ID 排列，重排保留当前选择、草稿与筛选，阅读期间的数据更新尽量保持当前气泡位置。

## 3. 当前协议与存储契约

ILV 仍为大端 uint16 类型、uint16 正文长度，4 字节帧头和 1 至 1024 字节 UTF-8 JSON。所有业务身份来自认证后的 Session；HTTP 错误码与 TCP 错误码分开解释。

| 协议 | 主要输入、输出和行为 |
|---|---|
| `2011 → 2012` | 登录取得的 `user_id/token` 认证，绑定身份并完成在线登记后返回成功 |
| `2021 → 2022`、`2023` | `recipient_id/text` 保存消息，返回 `message_id`；向接收方全部在线连接推送 ID、发送方和正文 |
| `2031 → 2032` | `after_message_id/limit`；本人收件升序，返回 `messages/next_message_id/has_more` |
| `2041 → 2042` | `peer_id/before_message_id/limit`；双方历史降序，返回对方 ID、消息数组、下一向前游标与 `has_more` |
| `2051 → 2052`、`2053` | `peer_id/greeting` 提交申请；返回申请 ID、对方和状态；首次创建推送给接收方 |
| `2061 → 2062` | `after_application_id/limit`；本人发出和收到的申请升序，返回双方 ID、对方用户名、验证消息、状态与创建时间 |
| `2071 → 2072`、`2073` | `application_id/action`，action 为 `accept/reject`；成功返回完整终态，首次改变广播给双方 |
| `2081 → 2082` | `after_peer_id/limit`；真实好友按对方 ID 升序，返回用户名、关系创建时间和分页状态 |
| `2101 → 2102` | `type/query`，type 为 `id/username`；精确公开资料搜索，不存在为成功空结果，只暴露用户 ID 与用户名 |
| `2111 → 2112` | `before_message_id/limit`；本人双方消息按对方汇总，每组最大消息 ID 倒序，返回对方资料及完整最后消息 |
| `2099` | `error/msg/request_id`，request_id 表示被拒绝的请求类型，不是请求序列号 |

分页 limit 均为 1 至 20，并同时受 1024 字节限制；空页保留请求游标，`has_more` 决定是否继续。`0` 在历史与最近会话中表示从最新开始。保存前检查消息能否装入收件、历史和最近会话的单条响应，不能只按输入正文长度判断；旧超长数据明确报错，不越过它推进游标。

查询不删除消息、不标记送达或已读。搜索完整用户名区分大小写，数字用户名必须选择用户名搜索类型；不支持模糊搜索。私聊仍不强制好友关系。

TCP 错误码沿用 `1001–1010`，阶段六补充 `1011` 好友存储故障、`1012` 申请不存在或不属于当前接收人、`1013` 处理终态冲突、`1014` 用户目录查询故障。消息、历史、最近会话存储故障使用 `1009`，响应装不下使用 `1004`；普通业务拒绝保留连接，非法协议沿用连接终止边界。

数据库脚本按顺序为：

| 脚本 | 作用 |
|---|---|
| [001_users.sql](../../server/common/mysql/schema/001_users.sql) | 用户 ID、唯一账号与密码派生材料，阶段五已完成 |
| [002_messages.sql](../../server/common/mysql/schema/002_messages.sql) | 双方用户外键、消息正文、创建时间及双方 ID 索引，阶段五已完成 |
| [003_friend_requests.sql](../../server/common/mysql/schema/003_friend_requests.sql) | 有向用户对唯一申请、pending/accepted/rejected 状态与接收方分页索引 |
| [004_friendships.sql](../../server/common/mysql/schema/004_friendships.sql) | 小 ID / 大 ID 唯一用户对和关系创建时间 |

已有阶段五数据库只需追加 003、004；本机两张表已存在，本次收尾没有重新建表。没有独立服务端会话表，最近会话由消息汇总得到。SQLite 由 Qt 首次使用时自动建表，位于程序旁 `chat-cache/user-<用户 ID>.sqlite`；备注与偏好仍使用 `client-preferences.ini`。

## 4. 构建、迁移和启动

从 `D:/cppsoft/codex/ChatGPT/UUchat` 执行。服务端使用 C++20、MSVC x64、`Visual Studio 18 2026`，当前 Boost 为 1.91.0，相关 vcpkg 依赖来自 `D:/cppsoft/vcpkg/installed/x64-windows/`。Qt 单独沿用 Qt 6.11.0 MinGW Kit，不能据此改用 MinGW 构建服务端。

现有构建目录可直接构建，本次实际执行成功：

```powershell
cmake --build .work/build/GateServer-mysql-msvc --config Release --target GateServer --parallel 4
cmake --build .work/build/ChatServer-mysql-msvc --config Release --target ChatServer --parallel 4
$env:Path = 'D:\Qt\Tools\mingw1310_64\bin;D:\Qt\6.11.0\mingw_64\bin;' + $env:Path
cmake --build .work/client-build --parallel 4
```

GateServer 保留验证码 RPC 的构建和 DLL 依赖，本次生成的 gRPC 代码构建出现上游 API 弃用警告，构建成功；聊天主线不要求运行验证码服务。首次配置和空白机器依赖安装继续参考[阶段五出口记录](stage-05-chat-mvp-exit.md)与对应存储教学单元，本轮未验证新机器安装。

本机使用 Redis 服务、MySQL 8.4.7 开发实例、数据库 `uuchat` 和应用账号 `uuchat_dev`。MySQL 未启动时可使用已初始化的数据目录启动；若服务已运行则复用，不再开第二个实例：

```powershell
$project = (Get-Location).Path.Replace('\', '/')
Start-Process -FilePath "$project/.work/deps/mysql-8.4.7-winx64/bin/mysqld.exe" `
  -ArgumentList "--defaults-file=$project/.work/mysql-dev/my.ini" -WindowStyle Hidden
```

已有阶段五数据库升级时，在启动新版 ChatServer 前执行新增脚本。以下用本机已配置的管理员选项文件，不把密码写入命令；本次因表已存在没有重跑迁移命令：

```powershell
Get-Content -Raw server/common/mysql/schema/003_friend_requests.sql | `
  & .work/deps/mysql-8.4.7-winx64/bin/mysql.exe `
    "--defaults-extra-file=$project/.work/mysql-dev/admin.cnf"
Get-Content -Raw server/common/mysql/schema/004_friendships.sql | `
  & .work/deps/mysql-8.4.7-winx64/bin/mysql.exe `
    "--defaults-extra-file=$project/.work/mysql-dev/admin.cnf"
```

两个终端分别加载应用密码并启动服务：

```powershell
$credentials = Get-Content .work/mysql-dev/credentials.json | ConvertFrom-Json
$env:UUCHAT_MYSQL_PASSWORD = $credentials.app_password

# 第一个终端：
& .work/build/GateServer-mysql-msvc/Release/GateServer.exe 8080

# 第二个终端重新加载相同环境变量后：
& .work/build/ChatServer-mysql-msvc/Release/ChatServer.exe 14514 2
```

ChatServer 参数为 `[port] [logic_concurrency]`，默认 `14514 2`。并发数 N 同时决定逻辑 worker 和 Context 数、ChatServer 的 MySQL 连接数；I/O worker 仍为 2。它不是按需借还的数据库连接池，轮询不识别哪个 Context 正空闲。GateServer 另外占用一条同步连接。

Qt 地址由可执行文件旁的 `config.ini` 指定，默认 HTTP 为 `localhost:8080`、TCP 为 `127.0.0.1:14514`。在已有 Qt PATH 的终端启动两个交互窗口：

```powershell
Start-Process -FilePath .work/client-build/UUchat.exe
Start-Process -FilePath .work/client-build/UUchat.exe
```

客户端现在依赖 Qt Sql 和 `QSQLITE` 驱动，开发环境使用 Kit 自带组件；独立部署需带上 `Qt6Sql.dll`、`sqldrivers/qsqlite.dll` 等运行文件，现有 CMake 安装部署脚本按目标依赖部署 Qt，不能只移动 EXE。本轮未执行独立安装包部署验证。

业务服务在各自终端 Ctrl+C 正常退出。若 MySQL 是本次手工启动且已不需要，使用已有管理员配置正常关闭：

```powershell
& .work/deps/mysql-8.4.7-winx64/bin/mysqladmin.exe `
  "--defaults-extra-file=$project/.work/mysql-dev/admin.cnf" shutdown
```

## 5. 阶段收尾、本次验收与复用证据

阶段收尾（`08cd75f`）实际构建 GateServer、ChatServer 的 MSVC x64 Release 工程、正式 Qt 客户端，并构建使用当前真实客户端源码的观察程序。两个独立 Qt 进程以 offscreen 模式连接真实 GateServer、ChatServer、Redis 和 MySQL，完成注册、HTTP 登录、TCP 认证、精确搜索、申请实时通知、同意后双方终态与好友列表更新、中文双向聊天和双向历史。

接收方退出后消息仍可保存；随后重启 GateServer 与 ChatServer，原账号身份、好友关系、申请终态和 4 条消息保留。重新登录分别验证同设备从缓存恢复，以及程序位于另一目录、没有本账号缓存时从最近会话找回仅发送会话。接收方自动补读离线消息，双方可继续查询完整历史，交错来源按 ID 去重。带 2 条活跃 Qt 连接正常停止 ChatServer 后，客户端保留当前会话并禁用发送、补读与刷新。

窗口截图已检查；测试 Qt 和业务服务正常退出，临时账号、消息、申请、关系和 Token 已清理，Redis Token 批次恢复，原有 Redis/MySQL 运行状态保留。本轮中间结果在 `.work/stage06-exit/`，脚本和详细过程不提交。

本次阶段验收重新构建 MSVC GateServer、ChatServer、正式 Qt 客户端及使用真实客户端源码的观察程序，并用 2 个独立 Qt 进程复验上述主链路，全部通过。业务服务重启后的关系与消息保留、同设备缓存与无缓存最近会话恢复、活跃连接正常停服分别通过；截图已检查，临时业务数据、Token 与测试进程已清理，Redis 批次及原有服务状态已恢复。本次结果保存在 `.work/stage06-acceptance/`，脚本与详细日志不提交。

以下是此前单元已验证的结果，本次只复用记录，不记成本次重新执行：

| 单元 | 已有验证与学习入口 |
|---|---|
| 1、2 | [服务端双向历史](../lessons/stage-06/unit-01-private-history.md)与 Qt 历史分页、身份隔离、消息交错、阅读位置保持；具体文件见阶段六教学目录 |
| 3–7 | 申请持久化、分页、实时通知、事务回滚、重复与冲突、多连接双方终态广播、好友列表与备注优先 |
| 8、9 | 业务资源归属与 strand，查询和写入分组时的阻塞隔离、同连接顺序及在途退出；该分组结构后来由单元 11 替换 |
| 10 | 两个 ChatServer 的独立连接竞争、同用户写入 ID 与提交顺序、重复申请、相反决定只有一个终态、无共同用户的独立写入 |
| 11、12 前置修订 | N=1/4 的连接数、单进程多查询和多写真实并行、同连接有序、好友竞争、在途写入退出与 Router 析构 join |
| 12 | 搜索 ID/用户名/数字用户名、大小写与公开字段、真实数据库断连返回错误、Qt 搜索后申请、换账号清理 |
| 13 | 最近会话双向汇总、仅发送会话、分页、身份隔离、消息响应大小边界、重启保留与数据库故障 |
| 14 | 4 个消息入口 SQLite 落盘、重开恢复、账号隔离、实际 SQLite 锁失败时继续聊天与后续补读保存 |
| 15 | 无缓存多页恢复、真实旧页晚于新推送、选择/草稿/筛选保持、另一连接写入后刷新、备注优先及读取失败重试 |

正式逐处源码讲解保存在 [阶段六教学目录](../lessons/stage-06/)，本交接记录只串起最终架构，不替代各单元文档，也不把前置读写分组架构说成最终实现。本轮没有重跑冻结验证码链路、全部故障用例或压力测试。

## 6. 保留的边界与后续风险

GateServer 仍在自己的单线程事件循环同步查库与派生密码。ChatServer 通过多 Context 并行使用独立连接，但每组内同步 SQL 会占用一个逻辑 worker，轮询可能把任务排到繁忙组，没有专用查询保留通道、自动扩缩容或数据库自动重连。业务错误后可重试不代表坏掉的连接已恢复；当前断连通常需重启相应业务服务。

相关用户的写入用账号行锁串行协调，保护事务和游标顺序，但同一热点用户的消息写入会互相等待。已有并行证据说明特定核心路径可以同时执行，不代表经过吞吐压测或适用于任意规模。消息与发送队列没有容量上限，最近会话汇总也未验证大规模性能。

好友申请同方向只有一条当前记录，拒绝后再次提交仍返回原记录；没有重新申请轮次、删除好友、好友分组、非好友禁聊或通知已读状态。同账号允许多条连接，消息推送到接收方全部连接，但发出方其他连接没有发出消息广播，只能刷新最近会话、查询历史或重新登录发现。

最近会话分页是动态查询，不是固定快照；未返回的会话在翻页期间更新后可移到当前游标之前，需要从 0 刷新。列表合并不按本轮结果删除本地会话。收件从 0 补读仍可能反复遍历旧消息，本地缓存不等于持久化收件进度。

SQLite 当前一次载入本账号全部消息、在 UI 线程同步读写，没有大数据分页、缓存清理、后台补写或加密。目录需可写；更换服务环境或重建数据库造成用户 ID 重用时应移走旧缓存。草稿、置顶、未读数、历史及收件游标尚未持久化，好友资料和申请仍由服务器恢复。列表时间是本地首次缓存时间，尚未改为服务器发送时间。

`2022` 仍只表示保存，`2023/2053/2073` 是一次在线投递，没有送达确认、已读回执、后台投递重试或发送请求幂等键。连接断开时在途发送结果可能未知；Qt 一次等待一条发送结果。Token 只在认证时校验，GateServer 启动轮换批次，已绑定连接不随 Token 到期自动撤销，当前不支持多个 GateServer 共享该启动策略。

服务端 MySQL 连接要求 TLS，但未配置 CA 身份校验；客户端 HTTP/TCP 没有新增 TLS。没有多 ChatServer 在线路由、心跳或空闲连接超时、自动重连、文件群聊服务、Linux 部署或生产环境验证。正常退出已验证；阶段四记录的 I/O worker 异常退出时信号等待可能阻碍自然结束的限制仍未修复。

## 7. 阶段验收与下一阶段入口

阶段六本次整体验收通过，收尾提交按阶段流程合入 `main`，保留阶段分支和真实提交历史。本次停在阶段六结束处，不创建阶段七分支，也不提前实现新功能。

建议阶段七从“单 ChatServer 心跳与空闲连接清理”开始：先规定协议、定时器归属、正常关闭与超时取消路径，使失联 Session 能退出在线索引，再按实际需要讨论在线状态和多 ChatServer。该建议尚未实现，需用户另行授权。
