# 阶段七：状态服务与并发出口记录

日期：2026 年 11 月 27 日。阶段分支：`stage/07-presence-concurrency`。阶段基线：`b8fe773`（阶段六补充单元 16 合入 `main`）。最终功能提交：`6459612`。

状态：`completed`。用户于 2026 年 11 月 27 日要求验收阶段七；本次核对出口、源码与已有记录，重新构建并复验三节点核心链路，阶段整体验收通过。验收基于 `4f8b3e1`，最终功能提交仍为 `6459612`；收尾提交按阶段流程合入 `main`，保留阶段分支。本次只修改交接文档与资料入口，未开始阶段八。

阶段七在已完成的账号、好友、历史和双方多连接同步基础上，增加连接存活检测、在线状态查询与订阅、数据库失效恢复、私聊发送幂等、多 ChatServer、StatusServer 节点与 Session 目录、动态节点分配和定向跨服通知。LogicRouter 可配置并行资源来自阶段六，本阶段没有重新引入。旧单元与阶段出口保留各自的历史快照，最终实现以本记录和当前代码为准。

## 1. 最终拓扑与职责

```text
Qt -- HTTP 注册/登录 --> GateServer -- 节点分配 RPC --> StatusServer
 |                          |                              |
 | 登录返回 ChatServer 地址  +-- MySQL 账号 / Redis Token    +-- Redis 节点与 Session 租约
 |
 +-- TCP/ILV --> ChatServer A、B、……
                  | NodeLease / SessionLease -- RPC --> StatusServer
                  | LogicRouter 的 N 组独立资源 ------> MySQL / Redis Token
                  + MessageRelay --------------------> Redis 实例专属 Pub/Sub 频道
```

| 对象或模块 | 最终职责、所有权与线程边界 |
|---|---|
| GateServer | 单线程 Asio/Beast HTTP 网关；独占同步 MySQL 连接，校验账号后通过公共 StatusClient 选节点，再签发 Redis Token 并返回地址 |
| ChatServer main | 拥有 2 个 I/O worker 的 AsioThreadPool、可配置 N 组资源的 LogicRouter 和 Server；生命周期覆盖在途任务收尾 |
| LogicRouter / LogicContext | 沿用阶段六架构：N 个 worker、N 组独立业务资源，每组 strand 串行使用本组 MySQL、TokenStore、存储和 Dispatcher；不同组可并行 |
| Session | 自己的 strand 管理 socket、解帧、身份、请求与发送队列，以及 idle timer；同连接业务一次只推进一条 |
| Server | strand 独占本机 Session UUID 所有权表、用户到多条 Session UUID 的在线索引及状态订阅索引；跨线程入口只提交操作 |
| NodeLease | 独立单线程 worker、同步 StatusClient 与 timer；登记本实例地址、续租和退出注销，不访问 Session 表 |
| SessionLease | 独立单线程 worker、同步 SessionClient、timer 与本机续租清单；登记、查询和精确注销用户位置，序列化清单访问 |
| MessageRelay | 生成进程实例 UUID，订阅自身实例频道；受 mutex 保护的发布队列接收其他线程提交，自己的线程独占订阅与发布网络操作 |
| StatusServer | gRPC worker 调用 NodeDirectory、SessionDirectory；Redis 保存共享状态，Lua 原子更新目录；main 的 Asio 只等待退出信号 |
| 公共 RPC DLL | `server/common/status` 的 UuchatStatusRpc.dll 通过 Pimpl 封装 gRPC；普通 C++ 头暴露值类型和客户端，隔离 BoringSSL 与主程序 MySQL/OpenSSL |
| Qt ChatConnection | 登录响应选点、TCP Token 认证、心跳和接收无响应检测；持久化待确认发送请求，沿用缓存、收件补读和历史查询 |

Router 不把 Session 固定绑定到某个 Context 或 OS 线程；每次业务由 Router 轮询选组，同连接顺序由 Session 的请求推进规则保证。此架构来自阶段六，阶段七补充失效恢复，没有新增按需借还的 MySQL 连接池。

## 2. 关键运行路径

### 登录、节点与连接登记

MessageRelay 生成的实例 UUID 在本次 ChatServer 进程生命周期内保持不变，重启生成新 UUID；NodeLease 和 SessionLease 使用同一个实例 ID。构造期间先完成实例频道订阅，再完成首次节点登记，失败则终止启动。节点登记地址来自实际监听端点，目前为本机回环地址。

GateServer 校验密码后调用 `StatusClient::get_available()`。StatusServer 通过 Redis 清理过期节点，再在有效节点中轮询返回地址；拿到地址后 GateServer 才保存 Token，响应包含 `user_id/token/chat_server`。目录为空或不可达时返回 HTTP 503、业务错误 1011，不继续签发此次登录 Token，也不回退到旧静态节点列表。这里的 1011 是 HTTP 业务错误，不能与 TCP 好友存储错误混淆。

Qt 按响应地址连接并发出 `2011`。Token 校验通过后，Session 经 Server strand 提交 SessionLease 登记；worker 经 SessionClient 调用 StatusServer，写入该用户的 `{instance_id, session_id}`。成功结果回到 Server strand，重新检查连接仍存在、服务未停止，再建立本机在线索引并允许 Session 返回 `2012`。登记失败不能返回认证成功；等待期间断开的连接补交精确注销。

节点和每条 Session 的租期均为 15 秒，续租周期均为“本轮操作结束后等 5 秒”。正常停止节点或连接主动注销，异常退出依靠租约失效。Session 注销先从本机续租清单删除，避免下轮续租重新登记已关闭连接；同账号其他 Session 不受影响。

### 双向连接存活与在线状态

认证后 Qt 每 15 秒发送 `2121 {}`，Session 直接返回 `2122`，不占用 MySQL 逻辑任务。Session 连续 45 秒未收到完整 ILV 帧就关闭本连接；普通业务完整帧也算活动，半帧字节、服务端发送成功不算。Qt 已认证连接连续 45 秒未收到经过现有处理的完整合法帧也主动断开，保留聊天与结果未知的发送，提示手动重新登录。尚无自动重连。

打开私聊发出 `2131`，以 `2132` 返回快照并替换当前连接的唯一订阅；`peer_id=0` 取消。Server 按被订阅用户去重查询跨服务 Session 目录，每轮查询结束后等 5 秒再查，变化才发 `2133`。成功且有有效位置为 `online:true`，成功空结果为 false，目录故障为 null。查询口径是整个共享目录，不能用本机末条连接断开推断用户全局离线；空结果也不区分账号不存在与当前离线，在线不代表已读。

### 私聊保存、重试与跨服通知

Qt 发送前生成 UUID，将接收人、正文和 UUID 保存到程序旁按账号组织的 `pending-sends.ini`，再发 `2021`。MySQL 消息表以 `(sender_id, request_id)` 唯一索引约束请求身份，存储事务比较已有记录的接收人和正文：首次保存返回新 ID；内容一致的重试返回原 ID；同 ID 不同内容返回 TCP 错误 1015。只有首次保存生成通知，`2022` 仍仅表示数据库保存成功。

业务完成后生成 `PendingDelivery{recipient_id, notification}`。当前通道覆盖私聊 `2023`、好友申请 `2053` 和处理结果 `2073`，按各业务规则同步双方全部在线连接。好友通知正文按查看人包含对方用户名，不把一方正文替换成统一正文。

```text
LogicContext 完成数据库业务
  -> Server::route_delivery(delivery)
      -> deliver_message：post 到本机 Server strand，投递本机全部目标连接
      -> SessionLease worker：经 StatusServer 查询目标用户有效位置
      -> 按 instance_id 去重、排除本机
      -> MessageRelay::publish_to：目标频道与 JSON 加入发布队列
  -> relay 线程：取队列，PUBLISH 到 uuchat:chat:instance:<目标实例 UUID>
  -> 目标 relay 线程：还原 PendingDelivery，只调用 deliver_message
  -> 目标 Server strand -> 本机所有目标 Session strand -> TCP 发送队列
```

JSON 只含嵌套 `delivery`，其成员为 `recipient_id`、`notification.id/body`；在 MessageRelay 发布与接收边界直接构造和读取，没有类型映射宏、额外 JSON 文件或转换函数。实例频道取代旧公共广播频道，也不再需要 `source` 字段。同一用户在目标实例有多条连接时只向该实例发布一次，再由该实例展开到多条 Session；接收端不再跨服路由，避免循环。

位置查询失败会保留已完成的数据库操作和本机投递，不广播兜底。即时通知与持久化恢复是不同路径；Pub/Sub 未提供可靠重投或端到端送达承诺。

### MySQL 恢复与退出

ChatServer 的某组连接发生致命连接错误时，本次请求返回原业务错误，并把本组标为未就绪。后续需要 MySQL 的新请求重新连接、准备本组语句，再执行该新请求；其他 Context 独占各自资源。GateServer 的 UserStore 同样在后续账号请求恢复失效连接。两者不自动重放失败请求，避免提交结果未知时重复写入；启动时 MySQL 不可用仍终止启动。

ChatServer 停止时提交 NodeLease 注销、停止并 join relay，随后关闭监听和 presence timer、停止各 Session；Session 在自己的 strand 取消 idle timer、关闭 socket 并清理自身索引。在途业务的 I/O work guard、Session 共享生命周期及 main 持有的 Server/Router 保持既有收尾关系；析构等待 NodeLease、SessionLease worker 后再销毁成员。停止 relay 不保证排空发布队列，退出期间未发布通知可以丢失；正常退出不等于完成所有远端实时投递。

## 3. 协议、存储与部署契约

ILV 保持大端 uint16 类型与 uint16 长度、4 字节帧头、1 至 1024 字节 UTF-8 JSON。阶段六已有好友、搜索、历史、最近会话和收件分页继续有效，详见[阶段六出口](stage-06-history-friends-exit.md)；双方完整私聊同步来自[阶段六补充单元 16](../lessons/stage-06/unit-16-multi-session-business-sync.md)。阶段七新增或改变的契约如下。

| 接口或存储 | 当前契约 |
|---|---|
| HTTP `/login` | 返回 `chat_server.host/port`；无有效目录节点或目录故障返回 503/1011 |
| `2011/2012` | 原 Token 认证增加等待远端位置登记的步骤，成功后才确认在线身份 |
| `2021` | 必须带 36 字符 `request_id`，与 `recipient_id/text` 一起传入；幂等冲突为 TCP 1015 |
| `2121/2122` | 应用层心跳请求与回应；未认证心跳拒绝 |
| `2131/2132/2133` | 在线快照与唯一订阅，`online` 可为 true、false、null |
| 节点 RPC | `RenewNode/RemoveNode/GetAvailableNode`，StatusClient 封装，默认每次调用 deadline 为 1 秒 |
| Session RPC | `RenewSession/RemoveSession/GetUserSessions`，SessionClient 封装，默认每次调用 deadline 为 1 秒 |
| `002_messages.sql` | `request_id CHAR(36) ... NOT NULL`，唯一索引 `uq_messages_sender_request`；不存在独立 005 迁移脚本 |
| Redis 节点目录 | `uuchat:status:nodes:lease/address/round_robin`，Lua 清理与轮询，时间来自 Redis TIME |
| Redis Session 目录 | `uuchat:presence:user:<用户 ID>`，ZSET 成员为 `<实例 UUID>:<Session UUID>`，各成员独立有效期，集合续 TTL |
| Redis 投递 | 仅订阅本进程 `uuchat:chat:instance:<实例 UUID>`，不再广播 `uuchat:chat:message` |

已有开发数据库需实际具有非空请求 ID 与唯一索引。`CREATE TABLE IF NOT EXISTS` 不会修改旧表，不能把运行新建表脚本当成完成旧表迁移。本阶段按开发库结构调整，不提供生产数据迁移兼容；保留数据时需单独设计迁移。

GateServer、ChatServer 与 Qt 应配套更新。新旧 ChatServer 的公共广播与实例频道不能混用；旧 Qt 版本可能无法正确表达 null 在线状态或生成当前必须的发送请求 ID。

## 4. 构建和运行入口

服务端为 C++20 / MSVC x64，现有构建目录使用 `Visual Studio 18 2026`。依赖及首次环境准备沿用[阶段五出口](stage-05-chat-mvp-exit.md)和[阶段六出口](stage-06-history-friends-exit.md)，StatusServer 新工程的配置入口见[单元 13](../lessons/stage-07/unit-13-statusserver-node-directory.md)。已有本机配置的增量构建命令为：

```powershell
cmake --build .work/build/StatusServer --config Release --target StatusServer --parallel 4
cmake --build .work/build/ChatServer-mysql-msvc --config Release --target ChatServer --parallel 4
cmake --build .work/build/GateServer-mysql-msvc --config Release --target GateServer --parallel 4
```

Qt 使用现有 Qt Kit，构建和客户端配置见[客户端 README](../../client/UUchat/README.md)。部署时保留 exe 旁生成的 DLL，特别是共用 UuchatStatusRpc.dll；CMake 既有构建后动作负责复制，不能只复制单个 exe。

先启动本机 Redis（6379）和项目 MySQL（默认 3306），在 GateServer 和 ChatServer 进程环境中设置 `UUCHAT_MYSQL_PASSWORD` 为本机应用账号密码；不把真实密码写进文档或 Git。然后分别在终端启动：

```powershell
.\.work\build\StatusServer\Release\StatusServer.exe 127.0.0.1:50052
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe 14514 2 127.0.0.1:50052
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe 14515 2 127.0.0.1:50052
.\.work\build\GateServer-mysql-msvc\Release\GateServer.exe 8080
```

ChatServer 参数依次为 TCP 端口、逻辑资源并发数、目录地址；默认分别为 14514、2、127.0.0.1:50052。GateServer 的 HTTP 端口由第 1 个命令行参数指定，目录地址从 exe 旁 `config.ini` 的 `[StatusServer] address` 读取，缺省访问同一默认地址；源码配置在 `server/GateServer/config.ini`。旧 `[ChatServers]` 静态列表已删除，修改目录地址后需确保各进程一致。

启动顺序为 Redis/MySQL → StatusServer → ChatServer → GateServer → Qt；登录时至少需要一个有效 ChatServer。聊天主线不需要 VarifyGrpcServer。GateServer 重启会轮换 Token 批次，测试重启或清库时注意已有凭据与连接身份，不能据旧连接推断新登录认证行为。

## 5. 本次验收与已有验证事实

出口整理提交（`4f8b3e1`）仅核对源码、Git 状态、既有构建日志和单元 18 结果，没有重新执行构建或业务测试。本次阶段验收重新构建 StatusServer、ChatServer、GateServer 的 MSVC x64 Release 工程与正式 Qt 客户端，全部成功；StatusServer 构建有上游 gRPC API 弃用警告。

本次复验使用真实 MySQL、Redis、StatusServer、GateServer 和 3 台 ChatServer，5 条参与者连接位于 2 台实例，另 1 条无关连接位于第 3 台实例。私聊 `2023`、申请 `2053` 和处理结果 `2073` 分别到达双方目标连接且每条一次，观察到只向目标实例频道发布，没有旧公共频道或无关实例投递；目录故障时数据库保存与本机投递仍通过。3 台 ChatServer 正常退出、测试位置清空，临时账号、消息、申请、好友关系和 Token 已清理，网关运行配置与 Token 批次已恢复，原有 Redis/MySQL 保持运行。本次结果位于 `.work/stage07-acceptance/`，临时脚本和详细日志不提交。

以下为此前单元已有验证的汇总，详细源码讲解保留在[阶段七教学目录](../lessons/stage-07/)；除上述三节点链路外，不记作本次重新执行：

| 单元 | 已有验证结论与演进关系 |
|---|---|
| 1–2 | 服务端完整帧活动与空闲清理、Qt 下行无响应约 45 秒断开、半帧不续期、普通响应保活与手动重登；MSVC/Qt 构建及真实客户端验证见对应单元 |
| 3–4、11 | 从本机快照/订阅扩展到跨服务目录查询；null 不等于离线，目录恢复后继续更新；以单元 11 及后续目录接入为最终口径 |
| 5、7 | ChatServer 独立连接失效和 MySQL 重启后的按请求恢复、GateServer 账号连接恢复、失败请求不自动补写 |
| 6 | 发送 UUID、重复请求复用消息 ID、冲突拒绝、待确认发送恢复；最终 SQL 合并入 002，后续修订取消可空字段并删除 005 |
| 8–10 | 建立跨服务私聊、通用业务通知与每 Session 独立位置租约；广播与直连 Redis 目录是中间状态，分别由单元 18、17 替换 |
| 12 | GateServer 返回 ChatServer 地址、Qt 按响应连接及真实 TCP Token 认证；静态选点后被单元 15 替换 |
| 13–15 | StatusServer MSVC 构建，真实 RPC 的有效节点轮询、重启保留、续租、正常注销及强退过期；GateServer 目录故障和空目录错误响应 |
| 16–17 | Session RPC 多实例多连接、独立过期、精确注销与故障返回；ChatServer/GateServer MSVC 构建，双节点认证等候登记、目录故障与恢复续租、未知在线状态和正常退出 |
| 18 | ChatServer MSVC Release 构建；真实 MySQL、Redis、StatusServer、GateServer、3 台 ChatServer 的私聊与好友通知定向投递、目录故障本机投递与退出清理 |

单元 18 的 5 条业务参与者连接分布在 2 台实例，另有第 3 台实例上的无关账号连接。`2023/2053/2073` 各到达双方全部目标连接，每条一次；Redis 频道观测确认不向第三台无关实例或旧公共频道发布，同实例多 Session 不导致重复发布。StatusServer 中断时消息仍保存并送达来源实例上的参与者，3 台 ChatServer 正常退出后测试位置为空。

本次构建覆盖最终 StatusServer、GateServer、ChatServer 和正式 Qt 客户端；运行复验采用 TCP 测试连接，客户端界面行为、心跳时长、MySQL 故障恢复和幂等细项沿用此前单元结果。未执行整套 Qt 界面回归、压力测试、新机器安装或 Linux 部署。

## 6. 保留的限制与后续风险

**投递可靠性。** MySQL 保存与 Pub/Sub 发布没有同一事务，发布失败、目录故障、订阅断线或目标迁移均可能遗漏实时通知。重复发送请求不会补发首次通知；没有持久化投递任务、确认重试、送达或已读回执。历史和申请查询可恢复数据库状态，但在线窗口不会因此自动实时补齐所有遗漏；新设备最近会话也只恢复每个对方的最后消息，完整记录仍需历史分页。

**目录吞吐与健康含义。** 每实例的 Session 查询、登记和逐连接续租串行经过一个 SessionLease worker；1 秒 deadline 只限制执行中的单次 RPC，不含队列等待。查询或连接多时可能挤压续租，不能保证任意负载下都在 15 秒内完成。StatusServer 的目录 Redis 客户端仍用默认连接池配置，未做吞吐测量。节点有效表示近期能续租，不证明 MySQL、Redis 消息通道或客户端到节点的网络都健康；强退节点在租期结束前仍可能被选中。节点与 Session 租约分开维护，并非跨目录原子快照。

**队列与延迟。** MessageRelay 复用订阅线程执行发布，空闲 select 最长等待 200 ms 后才处理新队列，批量同步发布会延后接收。出站队列没有容量上限，订阅断线期间可能积累；重连后继续处理不等于可靠队列。stop 不保证排空，逐条网络等待也意味着总退出时间不由一次 select 超时限定。Session 收发与业务队列同样未完成容量及背压设计。

**同步工作与恢复。** GateServer 同步账号 SQL、密码派生和最多约 1 秒的节点 RPC 占用唯一 I/O 线程；ChatServer 的同步 SQL/重连占用逻辑 worker。恢复只针对已启动服务的后续请求，不涵盖启动失败、所有 Redis 故障或结果未知事务的自动补偿。相关用户写入仍以账号行锁协调，热点账号写入会串行等待；已有并行设计不等于已有高吞吐结论。

**部署与安全。** 当前验证是 Windows 同机多进程，ChatServer 监听及登记回环地址，Redis/数据库地址沿用本机配置，尚未验证跨机器或 Linux。StatusServer 默认无 TLS/服务间认证，Redis 目录与路由不是对不受信任调用方开放的接口；未部署目录或 Redis 高可用。客户端 HTTP/TCP 未加 TLS，Token 仅在认证时检查，GateServer 启动轮换策略尚不适合直接部署多个网关。Qt 本地消息缓存及待确认文件未加密，程序目录需可写。

同账号多连接是当前明确行为，不新增互踢策略。没有文件、图片、群聊或语音视频后端；Qt 相关 UI 仅预留入口。阶段六缓存分页和游标持久化等限制继续存在，不把服务端保存消息等同于所有设备已经恢复全部本地记录。

## 7. 下一阶段入口

阶段七本次整体验收通过，收尾提交按阶段流程合入 `main`，不重写历史，保留 `stage/07-presence-concurrency`。本轮停在阶段七结束处，不创建、切换或更新阶段八分支；仓库已有同名后续阶段分支也不代表它们基于本次验收版本。

阶段八建议先确定文件消息元数据、存储和传输职责，选一个最小上传/下载目标，再逐步讨论图片、分块与断点续传。此处仅记录下一阶段建议，不视为方案验收或开工授权。性能专项和 Linux 部署仍按后续阶段范围独立推进。
