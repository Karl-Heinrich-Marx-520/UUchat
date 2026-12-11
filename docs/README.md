# 文档索引

- `teaching-plan.md`：课程目标、学习路线和原课程资料索引。路线内容用于规划；当前实现和验收事实以阶段记录为准。
- `handoff/`：阶段出口记录，是跨对话交接阶段状态、实现范围和验收证据的主要依据。
- `lessons/stage-阶段编号/`：按教学单元组织的代码讲解、设计说明和验证结果。
- [Windows 从源码构建](build-from-source-windows.md)：新电脑准备依赖并构建服务端与 Qt 客户端。
- [Windows 二进制下载](https://github.com/Karl-Heinrich-Marx-520/UUchat/releases/tag/v1.0.0)：下载并启动完整演示包。
- `personal-ai-agent-im-user-guide.md`：面向项目使用者的启动、登录、分布式私聊和 Personal AI Agent 演示教程。

当前执行范围（2026 年 12 月 11 日更新）：阶段七整体验收通过；阶段八分支 `stage/08-llm-private-assistant` 已完成模型请求客户端、私聊上下文和 UI 接入 3 个单元，Qt 构建通过，DeepSeek API 最小请求与演示摘要请求已返回 HTTP 200。详细实现见[阶段八教学单元](lessons/stage-08/)。

[阶段八出口记录](handoff/stage-08-private-chat-assistant-exit.md)汇总当前功能和运行边界。新使用者可从[Windows 源码构建教程](build-from-source-windows.md)准备依赖并构建服务端与客户端，再按[项目使用和演示教程](personal-ai-agent-im-user-guide.md)运行多节点和 AI 功能。阶段八教学单元依次说明异步模型接口、私聊上下文整理和聊天页交互。

阶段三出口和既有教学单元继续记录当时事实；当前取舍见 `teaching-plan.md` 的 1.2 节，不能把旧教程中的验证码或 StatusServer 要求重新当作 MVP 前置条件。

当前验收点：阶段七于 2026 年 11 月 27 日整体验收通过，最终功能提交为 `6459612`，本次验收基于 `4f8b3e1`。MSVC StatusServer、ChatServer、GateServer 和正式 Qt 构建通过，真实三节点复验定向消息与好友通知、目录故障本机投递及正常退出清理通过；客户端界面和其余故障细项复用既有记录。历史阶段出口保留当时事实，最终运行方式、协议与限制见阶段七出口。

阶段六源码讲解见[教学目录](lessons/stage-06/)：单元 1–2 讲双向历史，3–7 讲好友申请、处理和列表；8–11 从资源封装、读写分组推进到跨连接事务协调与最终 LogicRouter；12 讲用户搜索，13–15 讲最近会话查询、SQLite 缓存和 Qt 会话恢复。前置架构的历史实现以对应单元为准，最终资源归属以出口记录为准。

阶段六验收后的[补充单元 16：双方多连接同步](lessons/stage-06/unit-16-multi-session-business-sync.md)修复本人其他在线连接缺少发出消息与新申请通知的问题；构建与核心联调通过，用户于 2026 年 11 月 17 日验收并授权进入阶段七。阶段六出口继续保留验收时的历史快照。

[阶段七单元 1：心跳与空闲超时](lessons/stage-07/unit-01-heartbeat-idle-timeout.md)在 Session strand 内直接处理 `2121/2122`，Qt 每 15 秒发送，服务端连续 45 秒无完整帧则清理本条连接。MSVC/Qt 构建与实际时长核心验证通过，用户已验收；没有新增线程、数据库或客户端自动重连。

[阶段七单元 2：客户端无响应检测](lessons/stage-07/unit-02-client-response-timeout.md)在 Qt 用单调计时和单次 timer 检查接收活动，连续 45 秒无完整合法服务端帧即主动断开；保留聊天与未知发送正文，手动重登录重新计时。正式 Qt 构建与真实服务核心验证通过，用户已验收单元 2。

[阶段七单元 3：私聊对象在线查询](lessons/stage-07/unit-03-peer-online-query.md)用 Server strand 查询当前服务在线索引，Qt 打开私聊或刷新时展示快照；多连接、超时清理、旧结果隔离和断线未知的核心验证通过，已验收。单元 4 增加当前私聊对象的在线状态订阅，单元 5–7 补充 MySQL 恢复与消息幂等，单元 8–9 增加并推广跨服务业务通知，详见[阶段七教学目录](lessons/stage-07/)。

[阶段七单元 10：跨服务在线位置登记](lessons/stage-07/unit-10-cross-server-online-registry.md)新增独立登记 worker 与 Redis 用户有序集合，通过 Session 租约支持多服务查询、精确注销和崩溃后过期。MSVC 构建与双服务核心验证通过，用户已验收；Qt 状态展示在单元 11 接入，Pub/Sub 消息路由仍沿用广播。

[阶段七单元 11：跨服务在线状态查询与订阅](lessons/stage-07/unit-11-cross-server-presence.md)让 `2131/2132/2133` 使用跨服务租约，Server 用一个 timer 按被订阅用户去重查询，状态变化才推送；目录不可用时 Qt 显示未知，恢复后自动更新。MSVC、Qt 构建与真实双服务、远端进程崩溃、查询失败恢复的核心验证通过，用户已验收。

[阶段七单元 12：GateServer 轮询分配 ChatServer](lessons/stage-07/unit-12-gateserver-chatserver-routing.md)已验收，当时从静态节点列表返回地址，Qt 按响应选点，MSVC/Qt 构建和真实认证通过。静态列表属于中间实现，单元 15 已改为查询 StatusServer，不再作为当前运行配置。

阶段七单元 13–17 建立 StatusServer 节点与 Session 目录，并依次接入 ChatServer NodeLease、GateServer StatusClient 和 ChatServer SessionLease；目录状态由 Redis 租约保存，目录故障与离线分开表达。[单元 18：定向跨服投递](lessons/stage-07/unit-18-targeted-cross-server-delivery.md)按收件人实例集合向专属频道转发，已验证双方多连接及无关节点不接收。单元 1–18 均已验收；Pub/Sub 仍无可靠重投，完整边界见阶段七出口。

以下保留阶段五各单元的历史索引，描述对应单元当时的范围；其中未实现的好友、搜索、双向历史和本地缓存已由阶段六补齐。[阶段五单元 1](lessons/stage-05/unit-01-account-registration.md) 完成进程内账号密码注册、随机盐密码派生和 Qt 注册联调，账号存储后由单元 7 迁移至 MySQL。

[阶段五单元 2](lessons/stage-05/unit-02-login-token-authentication.md) 已实现 HTTP 登录、Redis 随机 Token 和 TTL、ChatServer 真实用户认证及 Session 身份绑定。GateServer 当前启动需要 Redis；VarifyGrpcServer 不参与注册登录链路。

[阶段五单元 3](lessons/stage-05/unit-03-qt-login-tcp-authentication.md) 接入 Qt HTTP 登录、TCP 建连与认证。该单元当时使用内存账号，账号存储后由单元 7 迁移，转发和聊天主界面分别由单元 10、11 完成。

[阶段五单元 4](lessons/stage-05/unit-04-chatserver-spdlog.md) 为 ChatServer 接入同步 spdlog 控制台日志，默认显示服务和连接生命周期，逐次网络收发细节调整为可选的 debug 级别。

[阶段五单元 5](lessons/stage-05/unit-05-online-session-index.md) 增加用户到 Session 的在线索引，认证后登记、断开时按连接精确注销；消息转发后由单元 10 完成。

[阶段五单元 6](lessons/stage-05/unit-06-mysql-foundation.md) 提前建立 MySQL 开发实例、独立 MSVC 连接库和 `users` 表，学习预处理语句与二进制字段读写。MSVC 构建和真实数据库核心读写已验证；该单元当时尚未迁移注册、登录，账号接入由单元 7 完成。

[阶段五单元 6 MySQL 入门源码讲解](lessons/stage-05/unit-06-mysql-beginner-walkthrough.md) 从 MySQL 服务、数据库、表和行的关系讲起，逐步解释连接对象、预处理语句、结果读取、二进制字段与事务回滚。

[阶段五单元 7](lessons/stage-05/unit-07-mysql-user-store.md) 将 `UserStore` 改为 MySQL 注册和查询，用户 ID 由数据库分配，账号跨 GateServer 重启保留。构建、真实注册登录、重启后稳定 ID、新 Token 认证与数据库断连响应已验证，并纳入本次阶段整体验收。GateServer 需要 MySQL、`UUCHAT_MYSQL_PASSWORD` 和 Redis；重启后须重新登录。

[阶段五单元 8](lessons/stage-05/unit-08-message-persistence.md) 新增 TCP 消息保存请求和 MySQL `messages` 表；接收方离线时仍可写入，保存成功响应含数据库消息 ID。MSVC 构建、协议测试、真实离线接收方写入、收发用户及正文核对、未认证/不存在用户/数据库故障分支已验证。11 月 9 日补充将长期存储依赖封装到共享 MessageDispatcher；接收方查询由单元 9 增加。

[阶段五单元 9](lessons/stage-05/unit-09-message-reading.md) 增加 `2031/2032` 收件查询，按已认证身份、消息 ID 游标、条数与帧体字节数分页。构建、身份隔离、分页与存储故障响应已验证；读取不删除记录或标记送达，Qt 补读后由单元 12 接入。

[阶段五单元 10](lessons/stage-05/unit-10-online-message-push.md) 保存成功后以 `2023` 向接收方全部在线 Session 推送，经 Server strand 与各 Session strand 排队发送，认证成功响应等待在线登记完成。多连接推送、离线保存及数据库失败不推送已验证；Qt 展示由单元 11 完成，无送达确认或后台重试。

[阶段五单元 11](lessons/stage-05/unit-11-qt-text-chat.md) 将认证成功入口接到聊天主窗口，收发 `2021/2022/2023`，按私聊会话维护消息与草稿。客户端另支持本地搜索、备注和偏好设置，预留界面不代表好友、群聊或附件服务端业务已实现。

[阶段五单元 12](lessons/stage-05/unit-12-qt-inbox-sync.md) 接入 `2031/2032` 自动分页补读，与实时推送按消息 ID 有序去重，完整成功页面才推进游标，读取失败可手动重试。新登录从 `0` 补读收件消息；没有本地缓存、完整双向历史或送达/已读确认。

项目协作规则见仓库根目录 `AGENTS.md`。遇到路线计划、旧教程和实际代码不一致时，按 `AGENTS.md` 的信息优先级，以实际代码和日志、阶段出口记录为准。


