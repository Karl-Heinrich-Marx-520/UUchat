# 阶段六单元 5：好友申请实时推送与登录自动查询

日期：2026 年 11 月 10 日。分支：`stage/06-history-friends`。状态：服务端 MSVC、Qt 构建与真实服务联调通过，待用户验收。

本单元让“申请保存在数据库”变成用户能直接看到的功能：在线时实时收到，离线时下次登录恢复。界面按用户要求放在“联系人 → 好友通知”，与私聊消息分开。现有申请表单也接入真实提交，便于直接演示。

## 1. 先确定数据来源与复用路径

原 `2051/2052` 只确认保存，`2061/2062` 只响应主动查询，所以接收方不会自动看见申请。Qt 也尚未解析这些协议。

本次没有新建推送服务或线程，而是复用文本消息已有的 `DispatchResult::delivery`：

```text
申请人 Session strand → 唯一逻辑线程
  FriendStore：保存申请并取得完整数据库记录
  MessageDispatcher：产生 2052 确认与可选的 2053 通知
    ├─ 原 Session strand → 发送队列 → 申请人
    └─ Server strand → 接收方所有在线 Session strand → 各自发送队列

Qt 认证 → 初始化本账号主窗口 → 2061/2062 自动分页
2053 推送与 2062 页面 → 同一种 FriendApplication → 联系人页按申请 ID 更新
```

MySQL 仍由 Server 拥有，FriendStore 仍借用连接，所有 SQL 在唯一逻辑线程执行。Qt 的连接、页面和状态仍在 UI 线程。通知对象拥有完整数据，跨异步边界不保存数据库字段视图。

代码依赖先从存储返回值开始，再改服务端分发，随后扩展 Qt 协议与页面，最后接主窗口和登录入口。

## 2. 存储先区分新建与重复，并返回可直接通知的记录

[FriendStore.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/FriendStore.h) 原 `FriendRequestResult` 只有 `id`、`status`，不足以生成带用户名、验证消息和时间的通知。本次改为：

```cpp
struct FriendRequestResult {
    StoredFriendRequest application;
    bool created;
};
```

`StoredFriendRequest` 已在上一单元定义，因此把结果类型移到它之后。`created` 表示本次是否插入，不是“对方在线”或“已经送达”。已有申请返回 `false`，新插入返回 `true`，让重复提交不会反复提醒接收方。

[FriendStore.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/FriendStore.cpp) 将 `find_request_` 从只查 ID 和状态扩展为 JOIN 用户表、查完整 6 列，与分页查询的列顺序一致。新增局部 `copy_request(row_view)` 统一复制 2 个 ID 与 4 个字符串；`read_requests()` 的原字段转换也改为调用它，避免提交与读取维护两份不同映射。

`submit_request()` 前面的目标存在检查保持。查重命中时返回：

```cpp
return FriendRequestResult{copy_request(result.rows().front()), false};
```

这里取得的是原验证消息和数据库状态，没有用重复提交的新正文覆盖。未命中则先执行原 INSERT，自动提交后，再用相同双方查询完整记录：

```cpp
database.execute(insert_request_.bind(requester_id, recipient_id, std::string(greeting)), result);
database.execute(find_request_.bind(requester_id, recipient_id), result);
return FriendRequestResult{copy_request(result.rows().front()), true};
```

第二次查询取得数据库生成的 ID、创建时间和当前用户名，确保推送与后续查询描述同一条记录。原来从 INSERT 结果单独取 ID，现在由完整查询取得，不再自行拼时间或把客户端附带身份当作资料。

当前单个逻辑线程串行提交，没有业务删除申请路径，所以插入后按用户对能查到该记录。外部管理员并发修改数据库不作为当前业务使用方式。

INSERT 与回查并非一个事务。如果写入后回查失败，接口会返回存储错误，此时记录可能已经保存；可以重新提交复用原记录，接收方也可以刷新或重新登录查询。这次没有用额外事务或后台通知重试掩盖这条边界。

## 3. 分发器返回通知动作，沿原在线索引发送

[MessageDispatcher.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/MessageDispatcher.h) 新增 `kFriendRequestNotification = 2053`，并把 `PendingDelivery` 注释从“已保存消息”扩展为“已保存业务通知”。结构本身不变，仍是接收用户 ID 和拥有正文的协议帧。

[MessageDispatcher.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/MessageDispatcher.cpp) 中 `handle_submit_friend()` 返回类型由 `protocol::Frame` 改为 `DispatchResult`，因为现在既有响应，也可能有投递动作。每个原有失败分支相应把错误帧包装成结果，身份变更为空、投递也为空，不会在失败时发通知。

字段验证与保存前的响应大小检查沿用上一单元。成功后先构造给申请人的 `2052`，ID 与状态从 `application->application` 读取；然后只在 `created` 为真时增加：

```cpp
result.delivery = PendingDelivery{
    peer_id, {kFriendRequestNotification, friend_request_json(saved).dump()}};
```

通知复用上一单元的记录序列化函数，正文为：

```json
{
  "application_id": 7,
  "requester_id": 10001,
  "username": "alice",
  "greeting": "你好",
  "status": "pending",
  "created_at": "2026-11-10 12:00:00.000000"
}
```

`2053` 是主动通知，没有 `error` 字段，也无需等待客户端先提交查询。保存前已保证单条完整页面可以装入 1024 字节，单条通知去掉页面外层后更小，不新增第二套长度规则。

switch 中原先包装单个响应帧的语句改为直接返回 `handle_submit_friend()` 的完整结果，保留它的 `delivery`。Session 原来的逻辑任务会先把投递交给 `server.deliver_message()`，再把申请人的响应投回原 strand。Server strand 查询用户的全部在线 Session，各自经 strand 和发送队列发送。相关 Session、Server 代码不需要改动。

因此发送方在业务完成后断开，也不阻止已经交给 Server 的通知；接收方离线时不保留内存通知队列，数据仍在 MySQL。认证流程已有“在线登记完成后再回复认证成功”，所以已认证 Qt 能参加在线路由。

## 4. Qt 先增加数据模型和两类请求状态

新增 [friendapplication.h](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/friendapplication.h)，定义 `FriendApplication`，包含申请 ID、申请人 ID、用户名、验证消息、状态、时间。它与 `ChatMessage` 分开，避免好友申请进入聊天框、消息未读计数或联系人自动发现路径。客户端 CMake 把头文件加入现有目标，没有增加 Qt 模块。

[chatconnection.h](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.h) 引入数据类型，增加申请提交、刷新接口，页面数据与进度信号，以及提交结果信号。新增 3 个状态成员：

| 状态 | 用途 |
|---|---|
| `friend_cursor_` | 当前查询链最后成功页面的申请 ID |
| `friend_syncing_` | 全连接是否正在查询申请 |
| `pending_friend_peer_` | 等待 `2052` 的目标，用来匹配结果和提交错误 |

分页和提交各等自己的结果，能与原文本发送、收件补读并行等待。错误 `2099` 按 `request_id` 区分 `2051` 与 `2061`，不使用一套共享的“忙碌”状态阻止正常聊天。

[chatconnection.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.cpp) 增加 `2051/2052/2053/2061/2062` 常量。`submit_friend_request()` 先检查已认证且没有在途提交，再检查对方有效、不是自己、验证消息的 UTF-8 字节数与编码后的请求帧大小；本地失败只发申请错误信号，不断开 TCP。通过后登记对方，再调用原 `send_frame()`，收到 `2052` 前不宣称已保存。

`sync_friend_requests()` 在已认证且没有查询链时，把游标设为 `0`、标记查询中、通知界面并请求首个页面。每次手动刷新也从 `0` 开始，这样未来已同意或已拒绝的旧 ID 可以更新状态；不只补新增 ID。刷新不会先删除界面已有记录，失败仍可查看旧列表。

`request_friend_page()` 只发送当前游标和 `limit=20`。成功页若有 `has_more` 就继续，不能用返回条数判断结束。

## 5. 解帧之后，推送与查询走统一记录信号

`handle_frame()` 增加 4 类分支。`2052` 要求已认证、有在途提交、申请 ID 正且对方匹配；先清除在途对方，再通知主窗口显示结果。`2053` 不依赖查询是否进行，解析成功就发 `friend_application_received()`；它不改 `friend_cursor_`。

`2062` 仅在查询中交给 `handle_friend_page()`。这个函数先确认数组和 `has_more`，再逐条用 `parse_friend_application()` 转成记录，核对申请 ID 严格递增且大于当前查询游标。记录解析共同检查字段和支持的 3 个状态，非法协议走原 `fail()`，避免把错误页面当成成功。

完整页面验证后，依次发布记录，才把查询游标写成最后一条 ID。空页游标应等于原值，且不能同时声称还有后续。最后按 `has_more` 请求下一页，或者解除查询状态、发完成信号。推送只发布记录，所以即使最新通知先到，也不会跳过还没查询的较早申请。

例如页面在途时推送申请 `20`，界面立即展示它；随后页面返回 `[16,17]`，游标只能推进到 `17`。下一页继续查询 `>17`，即使再次包含 `20`，页面按 ID 合并即可。

查询 `2099` 只终止刷新链、发失败信号，不清空列表或断开连接；提交 `2099` 只清空在途对方并发错误信号。用户可再提交或刷新。`reset()` 新增清空 3 个状态，使旧连接任务不会污染新账号。

## 6. 联系人页增加好友通知分区，消息与联系人保持各自语义

[workspacepages.h/.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/workspacepages.cpp) 的 `ContactsPage` 新增内部 `QStackedWidget`。原联系人搜索、列表、资料卡装入第一个页面；第二个页面显示好友通知状态、刷新按钮和通知列表。顶部“联系人”“好友通知”按钮切换这两个页面，主窗口原导航映射不变。

通知控件由页面的 QObject 树与列表持有。新增 `upsert_application()` 扫描现有列表项的申请 ID：已有 ID 只更新该行，没有则按 ID 降序插入，新申请显示在前。它保存申请人 ID 和状态作为行数据，用普通文本标签展示姓名、验证消息、时间，头像沿用本地生成头像。空验证消息显示默认文字，状态显示等待处理、已同意或已拒绝。

更新已有行时，先调用 `removeItemWidget()` 让列表解除旧控件登记，再设置新卡片，旧控件交给 Qt 延迟回收。直接删除仍受列表管理的控件曾在联调中造成崩溃，这个顺序修复了实际问题。

顶部括号显示列表记录总数，不是未读数。该函数不调用 `upsert_contact()`，不发聊天信号，不产生“收到申请就成为好友”的状态。当前同意、拒绝尚无服务端接口，列表仅显示处理状态及明确说明。

`begin_session()` 在装入新账号本地备注前清空通知、恢复联系人分区、启用连接状态，并准备等待自动查询。`set_connected()` 在断线时禁用刷新与申请提交，保留已有记录；`set_friend_syncing()` 统一控制刷新按钮和说明。原 `select_contact()` 也增加“已连接且不是自己”的申请按钮条件，避免断线仍提交。

## 7. 主窗口接信号，登录入口最后启动自动查询

[mainwindow.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/mainwindow.cpp) 把原“申请尚未接入”状态栏提示改为真实调用。联系人页仍发业务意图，主窗口调用 `submit_friend_request()`，仅成功提交到 Qt 发送缓冲时显示等待。服务器 `2052` 到达后才显示已保存及原记录状态，错误显示原因；不会把已提交或已保存写成已成为好友。

好友通知记录信号连接到 `ContactsPage::upsert_application()`，刷新按钮意图连接到 `sync_friend_requests()`；查询开始、完成和失败分别更新通知页说明。原网络失败与断开回调同时通知联系人页停止网络操作。

[logindialog.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/logindialog.cpp) 的认证成功回调保持先 `show_for_user()`、再隐藏登录框，随后调用原收件补读和新增的好友查询。顺序很重要：主窗口先清空旧账号状态，查询结果和推送随后到达，才不会被初始化清掉。

至此，一条在线申请是“数据库保存并回查 → 2053 → Qt 解帧 → 统一记录信号 → 好友通知按 ID 更新”；一条离线申请是“数据库已有记录 → 下次登录初始化 → 2061 自动分页 → 同一更新入口”。两条路径互补，不依赖谁先到达。

## 8. 使用与实际验证

沿原方式启动 MySQL、Redis、GateServer 和 ChatServer，无需新建表。构建仍分别使用服务端 MSVC 与现有 Qt Kit。两个账号登录后，在联系人页添加对方的本地 ID、选中并点击“申请添加好友”；接收方在“联系人 → 好友通知”查看实时结果。接收方先离线时，下一次登录会自动恢复；刷新可从数据库重读。

本机实际验证：MSVC Release 与 Qt 构建通过。真实 Qt 登录后自动读取 4 条离线申请，查询页面暂缓期间收到第 5 条实时通知，最终只展示 5 行，未生成私聊会话；同账号第二条连接也收到 `2053`。重复提交返回原 ID 且不重复通知，刷新错误保留连接和列表并可重试，Qt 表单提交取得保存确认且接收方收到真实内容。重新登录恢复正常，换账号清空原通知，空列表查询完成；SQL 故障没有产生虚假成功或通知。界面截图已检查，临时账号、申请、Token 和测试服务已清理。

当前没有送达确认、后台通知重试或定时轮询，推送错过后可通过刷新或重新登录恢复。申请处理、真正的好友关系、持久化未读状态和本地申请缓存仍待后续单元。本次停止在实时通知与登录自动查询完成处。
