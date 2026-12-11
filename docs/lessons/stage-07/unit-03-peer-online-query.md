# 阶段七单元 3：查询私聊对象的在线状态

阶段七单元 2 已由用户验收，本单元继续在 `stage/07-presence-concurrency` 上完成一个小目标：打开私聊或手动刷新时，取得对方在当前 ChatServer 的在线快照。服务端查询、Qt 展示和失败重试属于同一条可验证路径，不扩展为在线状态广播或跨服路由。

## 1. 先区分“连接在线”和“账号在线”

前两个单元已经让双方检测失联：Session 超时后注销 UUID，Qt 无响应时主动断开。但客户端导航栏“在线”只表示自己的连接已认证，聊天标题没有对方状态。

Server 已有 `online_sessions_`，类型是用户 ID 到 Session UUID 的 `unordered_multimap`。同一用户至少有一条已认证连接登记在表中，就视为在本服务在线；关闭 B1 后 B2 还在，账号 B 仍在线；最后一条连接正常关闭或超时注销后，才没有对应索引。

本单元不查用户目录，所以 `false` 准确含义是“查询时当前 ChatServer 没有该账号的已认证连接”。账号不存在、只在其他 ChatServer 登录和确实离线不会在此接口中区分。连接登记到清理之间仍存在检测延迟，在线也不表示对方当前看着窗口或已读消息。

## 2. 协议先承载对方 ID 与快照结果

`server/ChatServer/include/MessageProtocol.h` 新增 `kQueryOnlineRequest=2131` 和 `kQueryOnlineResponse=2132`，Qt 在 `chatconnection.cpp` 声明相同编号，ILV 和帧长度限制不变。

请求为 `{"peer_id":10002}`，成功响应为 `{"error":0,"msg":"ok","peer_id":10002,"online":true}`。返回 peer_id 是为了让客户端核对响应目标；online 必须是布尔值。只接受已认证请求和正 int64 对方 ID，未认证返回原 `2099/1005`，非法 JSON 使用 `1001`，字段错误使用 `1002`，错误帧仍以 `request_id=2131` 标识请求类型。

查询不返回连接 UUID、连接数量、其他用户资料，不修改消息、数据库、Token 或好友关系；当前允许已认证用户查询正整数 ID，不新增好友关系限制。

## 3. 先为 Server 增加只读异步入口

索引属于 Server strand，Session 和逻辑线程都不能直接读容器。`server/ChatServer/include/Server.h` 增加：

```cpp
void query_online(std::int64_t user_id, std::function<void(bool)> on_queried);
```

`Server.cpp` 内将账号 ID 和完成回调按值捕获，post 到 Server strand，在那里执行：

```cpp
on_queried(online_sessions_.contains(user_id));
```

查询、登记、移除现在都在同一个 strand 内串行观察索引，没有新增锁和第二份在线表。回调仍在 Server strand 执行，不代表可以读取 Session 字段；调用者必须再回自己的 strand 使用结果。快照对应 Server strand 实际执行到这一步的时刻，不是客户端打开页面时，也不是用户永久状态。

main 保持 Server 存活到 I/O 收尾，沿用原生命周期契约。这里只新增公开入口，没有改 Server 构造、成员归属、MySQL 连接或逻辑线程数量。

## 4. 在 Session 请求队首分流，不能直接绕过认证顺序

心跳在解帧时直接处理，因为 Qt 只在收到认证成功后发送。在线查询不同：客户端可能把认证请求和查询连续写进 TCP，因此不能在解帧时仅凭当前 user_id_ 拒绝查询。认证的逻辑结果尚未返回，不代表前面的认证最终失败。

`Session.h` 增加 `handle_query_online(const protocol::Frame&)`，约定调用时请求已经出队且 `processing_` 为真。`Session.cpp::dispatch_next()` 在取队首、弹队列、标记在途之后，增加对 2131 的判断：

```cpp
if (request.id == protocol::kQueryOnlineRequest) {
    handle_query_online(request);
    return;
}
```

因此前面的认证仍先运行、绑定身份、在 Server strand 登记在线并完成响应，才推进到这条查询。普通数据库业务继续走原 Router；在线查询走新的 Server 入口，避免让 Context 借用 Server 或让数据库层知道连接索引。查询仍可能等待同 Session 前面的业务，不承诺像心跳那样跳过本连接业务队列。

## 5. 查询输入、状态往返与保活

`handle_query_online()` 通过非抛异常 JSON 解析取得输入，然后按身份、解析结果、peer_id 类型和值依次判断。字段需是整数、正数且不超 int64 最大值；不接受字符串、缺失值或超范围无符号整数。错误统一构造现有 2099，使用原 send 队列，再清 `processing_` 并推进下一条，连接保持可用。

输入通过后复制 peer_id、Session strand 执行器，调用 Server 的异步查询。完成回调捕获 `shared_from_this()`，并为底层 I/O executor 建立 work guard：

```text
Session strand：校验请求，processing_=true
  → Server::query_online()：post 到 Server strand
  → Server strand：contains(peer_id)，调用 bool 完成回调
  → post 回原 Session strand：清 processing_，检查 stopped_
  → 未停止：编码 2132、入发送队列、dispatch_next()
```

Server 回调只搬运 self、结果与 guard，不读取 Session 身份或 stopped_。实际状态访问在 Session strand；停止后的结果丢弃，不重启请求链。self 保证对象还在，guard 保证正常退出不会在结果返回前让 I/O 先结束；二者用途不同。发送仍复用唯一在途写和原发送队列，不直接从 Server strand 写 socket。

同一连接的后续业务等本次结果应用后才继续，避免跨 strand 查询绕过原有顺序。其他连接在各自 strand 查询，不影响 Router 的数据库并行。

## 6. Qt 先维护一个在途目标，再考虑页面切换

`client/UUchat/chatconnection.h` 增加 `query_peer_status(peer_id)`、结果和失败信号，以及 `pending_status_peer_`、`queued_status_peer_`。它们分别表示当前等待响应的对象和期间用户最后想查询的对象，不是在线缓存。

为什么不能随意并发多个查询？成功帧有 peer_id，但错误帧只有请求类型，没有请求序号；同时发多条时无法可靠知道哪个失败。因此 `query_peer_status()` 只在已认证且正 ID 时发送，忙时不发第二条，而是覆盖 queued 为最新目标。A→B→C 快速切换，只需当前请求完成后查 C，不必让过时的 B 也占一个请求。

发送前先写 pending，保证任何后续响应都能找到目标。`2132` 分支要求 peer_id 与 pending 一致、online 是布尔值；不匹配按现有协议失败边界断开，不把乱码或旧结果当当前状态。`2099/request_id=2131` 则作为可恢复错误发布，不让一次状态查询失败中断聊天。

`finish_peer_status()` 复制当前目标和 queued，清两个 optional，发布带目标 ID 的结果或错误；若 queued 存在，再调用查询入口发送最新目标。`reset()` 同时清理两个字段，保证换账号、超时、重新登录不会继承旧目标。本单元没有增加长期在线状态缓存或新的网络线程。

## 7. 页面只展示当前对象的一次快照

`client/UUchat/chatpage.h` 增加 `peer_status_`、`refresh_status_` 和 `refresh_peer_status()`。构造函数把原标题下的装饰副标题换成小字号状态标签，右侧增加沿用现有图标风格的刷新按钮，没有新增独立弹窗或侧栏。

原 `select_conversation()` 仍先保存旧草稿、切换 ID、恢复新草稿、清未读、渲染并更新控件，最后调用 `refresh_peer_status()`。该方法先清旧颜色与提示，显示查询中；连接有效且有当前对象时向 ChatConnection 提交。断线后切换已有会话只显示未知，不发送请求。刷新不修改草稿、消息或历史游标。

结果回调只有 `connected_ && peer == current_peer_` 才改标签，显示绿色“在线 · 查询时状态”或灰色“离线 · 查询时状态”，工具提示说明仅为本 ChatServer 快照。旧会话结果先到时不会覆盖新页面；等 queued 的最新目标结果到达才显示当前对象状态。失败回调显示“在线状态未知 · 可刷新”，原因放在工具提示中，不把查询失败误当离线。

`set_connected(false)` 除原来的聊天保留和禁用控件，还把对方状态改为未知并恢复灰色。`update_controls()` 只在连接有效且有当前对象时启用刷新。旧在线快照不能证明对方此刻仍在线，自身断线也不能证明对方离线。

## 8. 完整运行过程与当前边界

```text
Qt 打开私聊 / 刷新
  → 唯一在途 2131(peer_id)
  → Session 请求队首，检查认证与输入
  → Server strand 读 online_sessions_
  → 原 Session strand 发送 2132(peer_id, online)
  → Qt 核对目标并结束在途状态
  → 当前页面匹配 peer_id 才显示查询时状态

B1、B2 已认证：B 在线
B1 关闭、B2 仍登记：B 在线
B2 正常关闭或心跳超时注销：下次查询 B 离线
```

本机 MSVC Release ChatServer、正式 Qt 与当前客户端源码观察程序构建通过。真实服务验证认证后立即查询、未认证和非法输入、无登记账号返回 false；B 两条已认证连接关闭一条后仍在线，最后一条实际 45 秒超时注销后刷新显示离线，再次认证显示在线。真实 Qt 验证自动查询、手动刷新、旧结果晚到与切换目标隔离、草稿保留、断线未知与禁用刷新；查询失败重试使用中转注入业务错误，未冒充真实数据库故障。截图已检查，临时账号、Token、进程清理，原有服务状态已恢复。这里没有实时状态订阅或广播、自动轮询全联系人、最后在线时间、跨 ChatServer 汇总、账号存在性判断和新增隐私权限规则。界面离线不禁止原有离线消息保存；“在线”也不是送达或已读确认。用户已验收单元 3。后续[单元 4](unit-04-peer-presence-subscription.md)扩展订阅与自动更新，本页保留单元 3 的实现范围及验证事实。
