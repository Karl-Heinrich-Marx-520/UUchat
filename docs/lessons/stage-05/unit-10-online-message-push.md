# 阶段五单元 10：保存成功后向在线接收方推送

日期：2026 年 11 月 9 日。状态：MSVC 构建与真实服务核心流程验证完成，待用户验收。

本单元承接单元 9。此前 A 发送消息后收到 `2022` 保存确认，B 只能主动发送 `2031` 查询。本次让 A 的消息保存成功后，服务端按 B 的稳定用户 ID 找到其全部在线 Session，并通过各 Session 的 strand 与发送队列推送 `2023`。

消息从业务结果进入 Server 路由，再进入目标 Session 发送，跨过三个状态边界。下面沿代码修改顺序说明每一步为什么发生、对象和数据怎样变化。

## 1. 原发送链路只返回发送方确认

单元 9 的发送函数是这样的：

```cpp
protocol::Frame handle_send_message(
    const protocol::Frame& request,
    std::int64_t sender_id,
    storage::MessageStore& messages);
```

数据库保存成功后，它只生成给发送方 A 的 `2022`：

```json
{
  "error": 0,
  "msg": "saved",
  "message_id": 42
}
```

随后 `MessageDispatcher::dispatch()` 把这个 `Frame` 包装成：

```cpp
DispatchResult{
    .response = 2022 Frame,
    .authenticated_user_id = std::nullopt
}
```

逻辑线程再把该结果投回 A 的 Session strand，A 的 `send()` 写出 `2022`。接收方 B 即使在线，也只能看到自己的网络连接保持打开，并不会收到一个“有新消息”的帧。

此时服务端已经有两个索引：

```text
sessions_
    Session UUID → shared_ptr<Session>

online_sessions_
    user_id → Session UUID
```

但发送链路没有使用 `online_sessions_`。而且业务函数也不能直接操作 B 的 Session，因为业务在逻辑线程执行，B 的 socket、发送队列和停止状态属于 B 自己的 strand。

因此本单元必须先让业务结果能够表达“还需要通知用户 B”，再逐层建立到 B 的 Session 的异步入口。

## 2. 先扩展 `DispatchResult`

修改从 [MessageDispatcher.h](../../../server/ChatServer/include/MessageDispatcher.h) 开始。

先增加：

```cpp
inline constexpr protocol::MessageId kMessageNotification = 2023;
```

`2022` 表示对发送方 A 的保存确认，`2023` 表示服务端主动通知接收方 B。

然后增加一个“待投递动作”：

```cpp
struct PendingDelivery {
    std::int64_t recipient_id;
    protocol::Frame notification;
};
```

这两个字段分别解决不同问题：

```text
recipient_id
    找哪个用户，是数据库用户 ID，例如 10010

notification
    给这个用户发送什么帧，例如 2023 + JSON
```

这里没有保存 Session UUID，因为业务层只收到用户 ID。也没有保存 Server 或 Session 指针，因为业务层不负责网络路由。

原来的结果结构是：

```cpp
struct DispatchResult {
    protocol::Frame response;
    std::optional<std::int64_t> authenticated_user_id;
};
```

现在增加第三个可选字段：

```cpp
struct DispatchResult {
    protocol::Frame response;
    std::optional<std::int64_t> authenticated_user_id;
    std::optional<PendingDelivery> delivery;
};
```

三个字段分别表示三件事：

```text
response
    给当前请求方回复什么

authenticated_user_id
    当前连接是否刚刚完成认证

delivery
    消息保存后是否还需要通知另一个在线用户
```

`delivery` 使用 `std::optional`，因为认证、回显、消息读取和错误请求都不需要投递，只有发送消息并且 INSERT 成功时才需要。

## 3. 保存成功后同时生成 `2022` 和 `2023`

修改 [MessageDispatcher.cpp](../../../server/ChatServer/src/MessageDispatcher.cpp) 后，`handle_send_message()` 的返回类型从 `protocol::Frame` 变成 `DispatchResult`：

```cpp
DispatchResult handle_send_message(
    const protocol::Frame& request,
    std::int64_t sender_id,
    storage::MessageStore& messages);
```

原来的执行顺序保持不变：

```text
解析 JSON
→ 检查 recipient_id
→ 检查 text
→ 检查单条读取页大小
→ 调用 save_message()
```

区别在于失败时现在要返回完整的业务结果。例如：

```cpp
return {
    error_response(request.id, ErrorCode::invalid_payload,
                   "positive int64 recipient_id and nonempty string text required"),
    std::nullopt
};
```

这段代码中的 `response` 是错误帧，`authenticated_user_id` 为空，第三个 `delivery` 默认构造为空。因此错误请求不产生任何投递。

数据库保存成功后，执行下面几步。

`save_message()` 返回消息 ID：

```cpp
std::optional<std::int64_t> message_id =
    messages.save_message(sender_id, recipient_id, text);
```

然后构造发送方确认：

```cpp
protocol::Frame response{kSendMessageResponse, nlohmann::json{
    {"error", 0}, {"msg", "saved"}, {"message_id", *message_id},
}.dump()};
```

这份帧表示：

```text
消息编号：2022
接收者：发送方 A
含义：消息已经写入 MySQL
消息 ID：42
```

接着构造给 B 的通知：

```cpp
protocol::Frame notification{kMessageNotification, nlohmann::json{
    {"message_id", *message_id},
    {"sender_id", sender_id},
    {"text", text},
}.dump()};
```

这份帧表示：

```text
消息编号：2023
接收者：接收方 B
含义：有一条新消息
消息 ID：42
发送方：A 的认证用户 ID
正文：hello
```

两份帧共享同一个消息 ID。客户端因此可以把实时通知与之后通过 `2031/2032` 读到的同一条消息对应起来。

最后返回：

```cpp
return {
    std::move(response),
    std::nullopt,
    PendingDelivery{recipient_id, std::move(notification)}
};
```

此时状态变为：

```text
response
    A 的 2022 保存确认

delivery.recipient_id
    B 的用户 ID

delivery.notification
    B 的 2023 通知
```

外层 `dispatch()` 的发送分支也相应改成直接返回：

```cpp
case kSendMessageRequest:
    return handle_send_message(request, *user_id, messages_);
```

因为它现在返回的已经是完整 `DispatchResult`，不需要再额外包装一次。

## 4. 为什么还需要 `Session::deliver()`？

现在业务层能够生成：

```cpp
PendingDelivery{
    .recipient_id = 10010,
    .notification = 2023 Frame
}
```

但还没有网络发送入口。

Session 原来的 `send()` 是私有函数，并要求调用时已经处于该 Session 的 strand 中。Server 路由发生在 Server strand，如果 Server 直接拿 B 的 `send_queue_` 或 `socket_` 操作，就会跨 strand 修改 B 的连接状态。

因此 [Session.cpp](../../../server/ChatServer/src/Session.cpp) 增加一个公共入口：

```cpp
void Session::deliver(protocol::Frame notification) {
    boost::asio::post(strand_,
        [self = shared_from_this(), notification = std::move(notification)] {
            if (self->stopped_) {
                return;
            }
            self->send(notification.id, notification.body);
        });
}
```

调用这个函数时没有真正发送数据，它只向 B 的 strand 提交任务。

对象和数据的变化是：

```text
Server 调用 B->deliver(notification)
    ↓
生成一个任务：
    持有 B 的 self
    持有 notification
    绑定 B 的 strand
    ↓
任务以后在 B 的 strand 中执行
```

任务执行时先检查：

```cpp
if (self->stopped_) {
    return;
}
```

如果 B 已经断开并停止，就丢弃这次通知。消息已经写入 MySQL，B 之后重连还能主动查询。

如果 B 仍在线，就调用：

```cpp
self->send(notification.id, notification.body);
```

于是 `2023` 与 B 自己的 `2032` 查询响应进入同一个发送队列。两者都可能同时到达 `send()`，但因为它们都先在 B 的 strand 中串行执行，所以 `send_queue_` 不会并发修改，`writing_` 也继续保证同一时刻只有一个 `async_write`。

## 5. `Server::deliver_message()` 负责找到 B 的所有连接

有了 `Session::deliver()`，还需要把用户 ID 转成 Session。

在 [Server.cpp](../../../server/ChatServer/src/Server.cpp) 增加：

```cpp
void Server::deliver_message(business::PendingDelivery delivery) {
    asio::post(strand_, [this, delivery = std::move(delivery)] {
        const auto [first, last] =
            online_sessions_.equal_range(delivery.recipient_id);

        for (auto entry = first; entry != last; ++entry) {
            sessions_.at(entry->second)->deliver(delivery.notification);
        }
    });
}
```

逻辑线程调用 `deliver_message()` 后，实际路由执行在 Server strand，因为两个哈希表都由 Server strand 管理。

假设：

```text
delivery.recipient_id = 10010
```

那么第一步查 `online_sessions_`：

```text
10010 → B1 的 Session UUID
10010 → B2 的 Session UUID
```

使用 `equal_range()`，因为 `online_sessions_` 是 `unordered_multimap`，同一用户可以有多条连接。

第二步对每个 UUID 去查 `sessions_`：

```text
B1 UUID → shared_ptr<Session B1>
B2 UUID → shared_ptr<Session B2>
```

然后分别调用：

```cpp
B1->deliver(notification);
B2->deliver(notification);
```

因此同一用户的两个客户端都会收到 `2023`。

如果 B 离线：

```text
equal_range() 返回空区间
循环执行 0 次
```

消息已经保存，发送方 A 仍然收到 `2022`，只是没有实时推送。

Server 不额外维护离线推送队列。B 重连以后仍通过单元 9 的 `2031/2032` 读取消息。

## 6. 把投递接入原有逻辑任务

Session 收到发送请求后，仍然先进入自己的请求队列，再把任务提交到逻辑池。

修改点在 [Session::dispatch_next()](../../../server/ChatServer/src/Session.cpp)。

逻辑线程调用：

```cpp
auto result = dispatcher.dispatch(request, user_id);
```

对于发送消息，这一步完成 INSERT 并返回：

```text
result.response
    A 的 2022

result.delivery
    B 的用户 ID + 2023
```

然后逻辑线程执行：

```cpp
if (result.delivery) {
    server.deliver_message(std::move(*result.delivery));
    result.delivery.reset();
}
```

第一步：

```cpp
server.deliver_message(std::move(*result.delivery));
```

把待投递动作从 `result.delivery` 移到 Server 的异步入口。逻辑线程本身不查在线索引。

第二步：

```cpp
result.delivery.reset();
```

把 `result.delivery` 清空，因为投递工作已经交给 Server。

此时 `result` 剩下：

```text
response = A 的 2022
authenticated_user_id = 空
delivery = 空
```

随后原来的第二次 `post` 把这个结果送回 A 的 Session strand：

```cpp
boost::asio::post(executor, [result = std::move(result), ...] {
    self->send(result.response.id, result.response.body);
});
```

A 的 Session 写出 `2022`。

这段代码解决了一个容易忽略的问题：即使 A 在保存完成后立刻断开，A 的响应会被丢弃，但 B 的投递动作已经单独提交给 Server，不会因为 A 的 Session 停止而消失。

## 7. 认证顺序也需要调整

这条推送路径让一个旧顺序问题变得重要。

原来的认证成功流程是：

```text
Session 写入 user_id_
→ 立即排队发送 2012
→ 提交 Server 在线登记
→ 登记完成后继续请求队列
```

于是可能出现：

```text
B 已收到认证成功
↓
Server strand 还没执行 B 的在线登记
↓
A 发消息
↓
Server 查不到 B
↓
消息保存了，但没推送
```

客户端看到的现象就是：B 明明已经登录成功，A 发来的消息却没有实时出现。

所以认证成功路径必须改成：

```text
Token 验证成功
→ Session strand 写入 user_id_
→ Server strand 登记 online_sessions_
→ 回到 Session strand
→ 发送 2012
→ 继续处理请求队列
```

代码中先登记：

```cpp
server.register_online_session(user_id, session_id,
    [self, response = std::move(result.response)]() mutable {
        boost::asio::post(self->strand_,
            [self, response = std::move(response)] {
                self->processing_ = false;
                if (!self->stopped_) {
                    self->send(response.id, response.body);
                    self->dispatch_next();
                }
            });
    });
```

`register_online_session()` 内部先执行：

```cpp
online_sessions_.emplace(user_id, session_id);
```

然后才调用登记完成回调。回调仍在 Server strand 中执行，它再把认证响应提交回 Session strand。

因此在 Session strand 中发送 `2012` 时：

```text
user_id_ 已经写入
online_sessions_ 已经登记
```

客户端收到认证成功以后，Server 已经能够找到这条连接。

## 8. 一条发送请求的完整执行顺序

假设 A、B 已认证，B 有 B1、B2 两个连接。

用户 A 发送：

```json
{"recipient_id":10010,"text":"hello"}
```

执行过程如下。

1. A 的 Session strand 从请求队列取出 `Frame(2021, json)`，设置 `processing_=true`，复制 `user_id_`，把逻辑任务提交到逻辑池。
2. 逻辑线程调用 `MessageDispatcher::dispatch()`。
3. `handle_send_message()` 解析 JSON，检查接收方和正文，调用 `MessageStore::save_message()`。
4. MySQL 插入成功，返回消息 ID `42`。
5. 业务构造 A 的 `2022` 和 B 的 `2023`，返回包含 `PendingDelivery{10010, notification}` 的 `DispatchResult`。
6. 逻辑任务调用 `Server::deliver_message()`，把投递动作提交到 Server strand。
7. 同一逻辑任务把 A 的 `2022` 响应提交回 A 的 Session strand。
8. Server strand 用 `10010` 在 `online_sessions_` 中找到 B1、B2 的 UUID。
9. Server 用 UUID 在 `sessions_` 中取得 B1、B2 的 `shared_ptr<Session>`。
10. Server 分别调用 B1、B2 的 `deliver()`。
11. B1、B2 各自在自己的 strand 中检查 `stopped_`，然后调用 `send()`。
12. A 的 Session 写出 `2022`；B1、B2 各自写出 `2023`。
13. 各自保持连接的用户收到消息。

数据流为：

```text
A 的 Session strand
    → 逻辑线程
        → MessageDispatcher
        → MySQL INSERT
        → DispatchResult
            ├─ Server strand：user_id → 全部 Session
            │      → B1 strand → 2023
            │      → B2 strand → 2023
            └─ A strand → 2022
```

## 9. 当前推送的含义和限制

`2022` 表示消息已经写入 MySQL。

`2023` 只表示服务端尝试把新消息推给当前在线连接，并不表示 B 已经处理，更没有“已读”状态。

B 收到通知后再使用 `2031/2032` 读取消息，可能读到同一个 `message_id`。因此客户端需要按消息 ID 去重。

当前没有实现：

```text
离线消息自动补推
推送失败重试
送达确认和已读状态
客户端持久化分页游标
Qt 对 2023 的展示
多 ChatServer 之间的在线路由
```

B 离线时，消息仍然保存，之后可以主动读取。实时推送只是让在线的 B 更快知道有消息，不取代数据库中的消息记录和分页查询。

## 10. 实际验证

本机复用已有 MSVC x64 Release 构建目录，ChatServer 增量构建成功。真实注册登录后，同一接收方的 2 条已认证连接均收到 `2023`，消息 ID 与发送方的 `2022` 一致；通知中的发送方来自认证身份，未认证连接没有收到通知。

关闭接收方一条连接后，另一条仍收到连续消息；通知与 `2032` 查询响应共用同一连接时，帧和内容均正确，查询与通知中的消息 ID 一致。全部接收方连接离线后，发送仍保存成功，重连认证后能主动读回原消息。断开 ChatServer 的数据库连接后，发送返回 `1009`，未产生推送或新增消息行。临时数据已清理，测试服务正常退出。

本轮验证范围为服务端协议调用与真实存储链路，Qt 推送展示尚未联调。
