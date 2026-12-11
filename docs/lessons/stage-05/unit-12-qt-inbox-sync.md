# 阶段五单元 12：离线收件补读与实时推送合并

日期：2026 年 11 月 10 日。状态：客户端构建与核心流程验证完成，待用户验收。

本单元补齐接收方的离线收件链路。发送方提交消息时，服务端始终先写入 MySQL；接收方在线时，服务端继续通过 `2023` 及时推送；接收方离线时，消息仍保存在数据库中，客户端重新登录后主动发送 `2031`，由 `2032` 分页取回当前账号收到的消息。补读过程中仍可收到实时 `2023`，客户端按消息 ID 合并两个来源，使最终展示有序且不重复。

本单元没有修改服务端、数据库表结构或 ILV 消息协议，代码改动集中在 Qt 客户端。服务端继续使用单元 9 的读取查询和单元 10 的在线投递。

## 1. 三个业务事实与各自负责的状态

发送成功、在线推送和离线补读表达的是不同事实。`2022` 表示消息已经写入 MySQL；`2023` 表示服务端尝试向当时在线的接收连接通知这条消息；`2032` 是接收方登录后从数据库读取自己的收件页。三者不能互相代替。

客户端围绕这些事实使用三种不同的数据：

```text
message_id       跨实时推送和补读页面识别同一条消息
inbox_cursor_    本次登录的补读已经成功覆盖到哪个消息 ID
unread           当前 Qt 界面本地记录的未读数量
```

`message_id` 是 MySQL 生成的稳定消息身份，负责去重。`inbox_cursor_` 只由成功的 `2032` 页面推进，负责下一轮分页从哪里开始。`unread` 是界面本次登录中形成的本地状态，不代表服务端已经记录送达或已读。

当前 `2031/2032` 读取的是当前认证账号收到的全部消息，不包含自己发出的完整历史。服务端从 Session 身份确定接收方，客户端不能提交另一个 `recipient_id` 来读取别人的收件箱。

## 2. 发送方离线投递时的服务端路径

发送方 A 发送 `2021`：

```json
{"recipient_id":10020,"text":"你好"}
```

请求先在 A 的 Session strand 中解帧，再提交到逻辑线程。[MessageDispatcher::handle_send_message()](../../../server/ChatServer/src/MessageDispatcher.cpp:116) 使用 Session 已有认证身份作为发送方，解析接收方和正文，然后调用 [MessageStore::save_message()](../../../server/ChatServer/src/MessageStore.cpp:21)。

保存函数先检查接收方账号存在，再执行：

```sql
INSERT INTO messages (sender_id, recipient_id, body)
VALUES (?, ?, ?)
```

插入成功后取得数据库自增 `message_id`。此时消息已经持久化，接收方 B 是否在线不影响保存结果。

逻辑线程构造发送方的 `2022` 保存确认和接收方的 `2023` 通知，并返回一个 `PendingDelivery`。Session 的异步逻辑任务收到结果后，先把投递动作交给 [Server::deliver_message()](../../../server/ChatServer/src/Server.cpp:82)，再把发送方响应投回 A 的 Session strand。

`Server::deliver_message()` 在 Server strand 中通过 `online_sessions_` 查找 B 的全部在线 Session。B 离线时，查询范围为空，这次推送没有目标连接；数据库中的消息仍然存在，等待 B 登录后补读。

## 3. 服务端分页读取接口

B 登录后主动发送 `2031`：

```json
{"after_message_id":0,"limit":20}
```

`after_message_id` 是非负排他游标，只读取 ID 大于该值的消息；第一次登录从 0 开始。`limit` 是请求条数上限，当前范围是 1 至 20。

ChatServer 的 Session 请求队列把 `2031` 提交到逻辑线程，[MessageDispatcher::handle_read_messages()](../../../server/ChatServer/src/MessageDispatcher.cpp:174) 使用 Session 认证身份作为接收方，调用 [MessageStore::read_messages()](../../../server/ChatServer/src/MessageStore.cpp:36)。预处理查询为：

```sql
SELECT id, sender_id, body, DATE_FORMAT(created_at, ...)
FROM messages
WHERE recipient_id = ? AND id > ?
ORDER BY id ASC
LIMIT ?
```

服务端实际多查询 1 条，用额外记录判断是否还有后续页面。得到查询行后，它把消息逐条装入 JSON 数组，同时控制完整 `2032` 帧体不超过 1024 字节。因此请求 `limit=20` 不保证返回 20 条，长正文可能让页面提前结束。

一页成功的正文结构为：

```json
{
  "error":0,
  "msg":"ok",
  "messages":[
    {"message_id":21,"sender_id":10010,"text":"离线一","created_at":"..."},
    {"message_id":30,"sender_id":10010,"text":"离线二","created_at":"..."}
  ],
  "next_message_id":30,
  "has_more":true
}
```

`next_message_id` 是本页最后一条实际返回消息的 ID。`has_more` 表示本次查询时还有未装入下一轮的消息，不承诺之后不会出现新消息。

读取不会删除消息，也不会标记送达或已读。重复提交相同游标可以再次得到相同记录。

## 4. 先给 ChatConnection 增加补读状态和信号

客户端修改从 [chatconnection.h](../../../client/UUchat/chatconnection.h:34) 开始。连接类原本管理认证、发送、推送和一条在途 `2022`；现在增加补读入口：

```cpp
void sync_inbox();
```

以及 4 个界面信号：

```cpp
void inbox_sync_started();
void inbox_page_received(const QVector<ChatMessage>& messages);
void inbox_sync_finished();
void inbox_sync_failed(const QString& reason);
```

`sync_inbox()` 隐藏 `2031`、JSON 字段和分页规则；4 个信号分别通知页面补读开始、收到一页、正常结束和业务失败。逐页发布消息使客户端可以在每个往返后立即显示已完成页面，不必等整个历史全部读取完才更新界面。

连接内部增加：

```cpp
qint64 inbox_cursor_ = 0;
bool inbox_syncing_ = false;
```

`inbox_cursor_` 表示本次登录中最后一次成功接收并交付给页面的消息 ID，不是用户阅读位置。`inbox_syncing_` 表示当前是否存在一条分页链，从第一页请求一直保持到正常结束或业务失败。

之所以一次只允许一条补读链，是因为当前 `2032` 没有客户端请求序号。自动补读和按钮点击若同时启动，两条响应的归属无法可靠对应。连接层通过 `inbox_syncing_` 保证同一时间只等待一页。

头文件增加 `QVector`，用于按值发布一页 `ChatMessage`；`.cpp` 增加 `QJsonArray`，用于遍历 `2032` 的 `messages` 数组。

## 5. 从认证成功进入补读

补读入口实现于 [ChatConnection::sync_inbox()](../../../client/UUchat/client/UUchat/chatconnection.cpp:95)：

```cpp
if (!is_authenticated() || inbox_syncing_) {
    return;
}
inbox_syncing_ = true;
emit inbox_sync_started();
request_inbox_page();
```

第 1 步检查认证状态，没有有效 Session 身份不能提交读取业务。第 2 步检查已有补读链，防止重复启动。

通过后先把 `inbox_syncing_` 设为真，再发出开始信号。若先发信号、后设置忙状态，页面回调中的一次重复触发可能重新进入 `sync_inbox()`。最后才发送第一页请求。

这里的函数返回只表示第一页请求已经进入 Qt 发送缓冲，不代表服务端已经读取或返回任何消息。

## 6. request_inbox_page() 只发送请求，不推进游标

[request_inbox_page()](../../../client/UUchat/client/UUchat/chatconnection.cpp:106) 编码：

```cpp
send_frame(kReadMessagesRequest,
           QJsonObject{{"after_message_id", inbox_cursor_}, {"limit", 20}});
```

当前游标由连接对象提供，页面不需要自己拼 JSON。`limit=20` 只是请求上限，最终页面还可能受 1024 字节帧体限制。

这个函数故意不修改 `inbox_cursor_`。只有 `2032` 页面完成解析并交给页面后，才提交新游标。若请求发出时提前推进，而响应失败或尚未到达，重试会跳过尚未成功装载的消息。

补读期间原有 `2021/2022` 发送路径仍然可用，`2023` 推送也继续接收。`pending_message_` 管理发送响应，`inbox_cursor_` 管理分页响应，两者职责独立。

## 7. 通用 2099 分支先识别补读业务失败

[ChatConnection::handle_frame()](../../../client/UUchat/client/UUchat/chatconnection.cpp:152) 原来收到 `2099` 后统一进入连接级拒绝。本单元在通用失败前增加：

```cpp
if (is_authenticated() && inbox_syncing_
    && response.value("request_id").toInt() == kReadMessagesRequest) {
    inbox_syncing_ = false;
    emit inbox_sync_failed(...);
    return;
}
```

只有补读链正在执行、`request_id` 又是 `2031` 时，才将其解释为读取业务失败。函数先结束分页忙状态，再发出带原因的失败信号，然后返回，不进入后面的 `fail()`。

数据库读取失败不应关闭仍然有效的认证连接，也不应把失败显示为空收件箱。已经成功的页面、消息和游标都保留；用户可以在数据库恢复后从最近成功页之后重试。

网络断开、非法 ILV 帧或无法解释的协议错误仍走原来的连接失败路径。补读业务失败与连接失败必须保持不同。

## 8. 成功 2032 进入专门的页面处理函数

补读中的成功响应由：

```cpp
if (is_authenticated() && inbox_syncing_
    && id == kReadMessagesResponse && error == 0) {
    handle_inbox_page(response);
    return;
}
```

交给 [handle_inbox_page()](../../../client/UUchat/client/UUchat/chatconnection.cpp:223)。条件同时要求认证有效、补读链正在执行、帧号正确和业务错误码为 0。

实时 `2023` 分支位于它之前。`2023` 没有 `error` 字段，只构造接收消息并发出 `message_received()`；`2032` 才进入分页处理。补读期间两种帧都能被处理。

## 9. 第一阶段：整页转为独立消息并校验游标

`handle_inbox_page()` 不直接把 JSON 发给页面，而是先检查：

```cpp
response.value("messages").isArray()
response.value("has_more").isBool()
```

然后复制当前游标：

```cpp
auto last_id = inbox_cursor_;
```

这个局部值表示“本页全部有效后可以提交到哪里”。在整页验证完成前不修改成员游标。

逐行读取 `message_id`、`sender_id` 和 `text`，要求消息 ID 严格大于本页上一条 ID，发送方是正用户 ID，正文是字符串。接收方统一填当前认证用户，状态为 `Received`：

```cpp
messages.push_back(ChatMessage{
    id, sender, user_id_, text, ChatMessage::Status::Received
});
last_id = id;
```

`ChatMessage` 和其中的 `QString` 拥有转换后的数据，不引用 `QJsonObject` 内部视图。

遍历后检查服务端 `next_message_id` 是否正好等于 `last_id`，并检查 `has_more=true` 时页面不能为空。服务端游标与页面内容不一致时，客户端无法安全决定下一页从哪里开始，因此把它当作协议错误结束连接。此时不会提交新的游标。

## 10. 第二阶段：先交付页面，再提交游标和请求下一页

整页有效后按以下顺序执行：

```cpp
emit inbox_page_received(messages);
inbox_cursor_ = last_id;
if (has_more) {
    request_inbox_page();
} else {
    inbox_syncing_ = false;
    emit inbox_sync_finished();
}
```

先发出整页信号，Qt 的直接连接会立即让 `ChatPage` 合并这一页。页面处理完后控制权返回连接对象，连接才提交新游标并决定下一页。

`has_more=true` 时立即按新游标发送下一轮 `2031`。`has_more=false` 时才结束分页链并发出完成信号。完成信号放最后，因此页面看到“补读完成”时，所有成功页面已经先交付。

## 11. 实时推送为什么不能推进补读游标

假设数据库中接收方有 ID 10、20、30、40、50，客户端刚完成到 30，此时实时推送先带来 50：

```text
inbox_cursor_ = 30
收到 2023，message_id = 50
下一次 2031 仍请求 after_message_id = 30
```

ID 50 只证明这一条消息已经到达显示层，不能证明 31 至 49 已经补读。如果 `2023` 把游标改成 50，下一次请求只读取 50 以后，ID 40 会被跳过。

因此 `2023` 分支只发出 `message_received()`，完全不访问游标。补读覆盖范围和实时展示由此分开。

## 12. 页面增加补读状态和手动重试入口

[chatpage.cpp](../../../client/UUchat/client/UUchat/chatpage.cpp:68) 在会话列表底部建立独立 `footer`，其中包含：

```text
inbox_status_    QLabel，显示补读中、完成或失败原因
sync_inbox_      QPushButton，手动开始或失败后重试
```

按钮位于会话列表下方，即使没有当前私聊也可以看到状态并重试。按钮提示明确说明读取当前账号所有会话的收件消息，不包含自己发出的完整历史。

`chatpage.h` 增加两个控件指针和页面侧 `inbox_syncing_`。页面侧布尔值只控制文字和按钮可用状态，真正的网络分页状态仍由连接对象管理。

## 13. 按钮与连接信号怎样接通

按钮点击直接调用连接入口：

```cpp
connect(sync_inbox_, &QPushButton::clicked,
        connection_, &ChatConnection::sync_inbox);
```

页面不写 `2031` 或 JSON。4 个信号分别执行界面状态变化：

```text
inbox_sync_started  页面标记补读中，显示提示并刷新控件
inbox_page_received 逐条调用 append_message() 合并整页
inbox_sync_finished 页面结束忙状态，显示补读完成
inbox_sync_failed   页面结束忙状态，显示失败原因
```

整页中的消息可能来自多个发送方，因此每条都交给统一合并入口，由 `sender_id` 决定归属会话。这里不能把整页当作当前私聊的连续历史。

## 14. append_message() 改成有返回值的有序插入

单元 11 的逻辑是在没有相同 ID 时 `push_back()`。接入分页后，消息到达顺序不再保证单调：

```text
实时推送先到：ID 50
旧补读页后到：ID 30
```

若直接追加，容器顺序会变成 50、30。因此 [append_message()](../../../client/UUchat/client/UUchat/chatpage.cpp:304) 使用 `std::lower_bound()` 找到第一个 ID 不小于当前消息的位置，并把容器维护为升序。

它先判断该位置是否已有相同 ID：

```cpp
const bool inserted =
    existing == messages.end() || existing->id != message.id;
```

如果相同 ID 已存在且传入的是收件消息，直接返回 `false`。实时推送与补读页因此可以得到同一个结果：只保留一个气泡，不重复增加未读，也不重复更新时间。

如果相同 ID 已存在且传入的是保存确认，则允许替换原记录，保留单元 11 的自发自收状态。

返回 `bool` 表示本次是否真正插入新消息，实时推送回调只有收到 `true` 才显示“收到新消息”提示。

## 15. 摘要、本地时间和未读数按有序结果更新

插入前先判断新消息是否位于最新位置：

```cpp
const bool latest =
    messages.isEmpty() || message.id >= messages.back().id;
```

只有不早于当前最后一条的消息才更新列表的本地装入时间。当前时间字段表示“客户端本次装入最新消息的时间”，不是数据库 `created_at`。

会话摘要统一取：

```cpp
messages.back().text.simplified()
```

旧补读页后到时，最后一条仍是最新消息，因此不会用旧页正文覆盖最新摘要。

未读数只在以下条件同时成立时增加：

```text
本次确实插入了新消息
消息来源是 Received
会话不是当前正在查看的会话
```

实时 `2023` 与补读 `2032` 中的同一 ID 只会让第一条增加一次未读。保存确认不增加收件未读。

## 16. 页面初始化、断线和控件状态

[ChatPage::begin_session()](../../../client/UUchat/client/UUchat/chatpage.cpp:239) 增加：

```cpp
inbox_syncing_ = false;
inbox_status_->setText(tr("等待补读收件消息…"));
```

登录初始化时先清空旧账号的会话、备注、搜索和编辑状态，补读随后才开始。

`set_connected(false)` 清除页面补读忙状态，并提示重新登录后从头补读。连接对象的 `reset()` 同时执行：

```cpp
inbox_cursor_ = 0;
inbox_syncing_ = false;
```

客户端没有持久化消息，因此新登录必须从 0 重新读取。若只保存游标而清空本地消息，下次会从中间开始，永远看不到之前的内容。

`update_controls()` 使用 `connected_ && !inbox_syncing_` 控制补读按钮；原有发送条件继续独立计算，所以补读不会锁住正常聊天。

## 17. 登录成功后最后才启动补读

[logindialog.cpp](../../../client/UUchat/client/UUchat/logindialog.cpp:38) 的认证成功回调增加：

```cpp
main_window_->show_for_user(user_id);
hide();
chat_->sync_inbox();
```

`show_for_user()` 会先调用 `ChatPage::begin_session()` 清除旧账号数据，再初始化主窗口。补读必须放在它之后。如果提前读取，先到消息可能被后面的初始化清空。

启动补读时不需要再次发送 Token。`2012` 已经让 ChatServer 的 Session 绑定用户身份，`2031` 直接使用这个认证身份。

## 18. 区分收件补读和完整双向历史

聊天页右上角原菜单的“从服务器加载历史消息”改为“完整双向聊天记录（待接入）”。[mainwindow.cpp](../../../client/UUchat/client/UUchat/mainwindow.cpp:74) 的状态栏提示改为：

```text
收到的消息会自动补读；完整双向聊天记录查询尚未接入。
```

当前 `2031/2032` 只读取当前账号收到的消息，无法恢复自己发出的历史。账号级收件补读放在会话栏底部；按当前私聊查看双方完整历史仍需要新的服务端查询接口。

## 19. 补读和实时推送同时发生时的服务端帧顺序

接收方 B 登录后从游标 20 补读，同时 A 发来消息 ID 50。A 的 Session 保存消息并产生 `2023`，Server strand 找到 B 的在线 Session；B 的 Session 同时可能在发送 `2032` 或请求下一页。

[Server::deliver_message()](../../../server/ChatServer/src/Server.cpp:82) 最终调用目标 Session 的 [Session::deliver()](../../../server/ChatServer/src/Session.cpp:73)，`deliver()` 再投递到 B 的 Session strand：

```cpp
asio::post(strand_, [self, notification] {
    if (!self->stopped_) {
        self->send(notification.id, notification.body);
    }
});
```

补读响应和实时推送都进入 [Session::send()](../../../server/ChatServer/src/Session.cpp:220) 的同一个发送队列。队列控制在途 `async_write` 数量，完成一帧后才发送下一帧。服务端可能产生以下顺序：

```text
2032(21~30) → 2023(50) → 2032(31~40)
2023(50) → 2032(21~30) → 2032(31~40)
```

两种顺序都合法。服务端没有承诺实时推送一定早于或晚于补读页，客户端必须同时接受。

## 20. 客户端接收交错帧后的完整处理

`read_frames()` 从 socket 中按 ILV 边界逐帧处理。一次 `readyRead()` 即使同时收到 `2032` 和 `2023`，也会依次调用 `handle_frame()`：

```text
2023  → message_received()，更新页面，不修改 inbox_cursor_
2032  → 校验并发布整页，页面合并后再推进 inbox_cursor_
```

假设先收到 `2023(message_id=50)`，再收到 `2032([21..30], next=30)`：

```text
页面先归入 ID 50
补读游标仍为 20
合并本页后游标才变成 30
下一请求读取 30 之后
```

31 至 49 不会因为 50 已经显示而漏读。

假设补读页先带入 50，随后又收到同一个 `2023(50)`，`append_message()` 找到已有 ID 后返回 `false`，不重复插入、不重复增加未读，也不重复提示新消息。

完整分页和实时推送交错的情况可以收敛为：

```text
2031(after=0)
← 2032(page1, next=20, has_more=true)
← 2023(message_id=50)
→ 2031(after=20)
← 2032(page2, next=42, has_more=true)
→ 2031(after=42)
← 2032(page3, next=50, has_more=false)
```

即使 ID 50 在第三页之前已经通过推送显示，第三页再次包含 50 时也只执行一次去重。

## 21. 补读失败、推送继续和手动重试

补读请求遇到数据库故障时，ChatServer 返回：

```json
{"error":1009,"msg":"message storage unavailable","request_id":2031}
```

客户端清除连接和页面的补读忙状态，显示失败原因，但保留认证连接、已有消息和最近成功游标。期间实时 `2023` 仍可继续进入页面。

用户点击重试后，从最近成功页之后继续请求。已经合并的消息仍会参与 ID 去重。只有网络断开或无法解释的协议错误才关闭连接；重新登录后游标归零，从收件箱开头重新补读。

## 22. 完整执行链与边界

接收方离线时，发送方提交 `2021`，服务端保存 MySQL，返回发送方 `2022`；接收方没有在线 Session，当次 `2023` 没有投递目标。

接收方登录后，认证成功，主窗口先清除旧账号数据，客户端从游标 0 发出 `2031`。服务端使用 Session 身份查询接收方消息，分页返回 `2032`；客户端转换为 `ChatMessage`，聊天页按发送方归档、按消息 ID 有序合并，连接在页面处理完成后推进游标，再按 `has_more` 继续或结束。

期间 `2023` 可以随时插入，只更新展示合并，不推进补读游标。数据库决定消息是否保存，实时推送决定在线时能否及时显示，补读游标决定离线收件查询覆盖到哪里。

当前客户端只恢复自己收到的消息，不恢复自己发出的完整历史，不删除或标记数据库记录，也没有已读确认、持久化消息缓存、自动重连或大量历史虚拟列表。重启客户端后，本次内存消息会清空并重新补读，列表时间仍是本地装入时间，未读数只是本次登录的界面状态。
