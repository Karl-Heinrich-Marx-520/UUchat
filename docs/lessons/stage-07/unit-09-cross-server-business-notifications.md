# 阶段七单元 9：通用业务通知的跨服务转发

阅读说明：第 1–6 节记录单元 9 首次实现的先后过程。单元 10 后按用户建议整理了 JSON 转换，当前代码使用嵌套的 `source/delivery` 格式；第 7 节说明这次整理及其源码调用关系。

## 1. 从单元 8 的限制开始

单元 8 建立了私聊 `2023` 的跨 ChatServer 转发，但来源服务的 `Server::route_delivery()` 只为 `kMessageNotification` 调用 `MessageRelay::publish()`。好友申请 `2053` 和处理结果 `2073` 虽然已经产生 `PendingDelivery`，也会经过 `route_delivery()`，却只在来源服务本地投递。同一账号连接另一台 ChatServer 的窗口收不到这些实时变化，需要查询或重新登录恢复。

问题还有另一半：单元 8 的广播没有携带通知编号，订阅端固定把所有正文组装成 `kMessageNotification`。如果只删除 Server 中的判断，好友通知正文就会被冠以私聊编号 `2023`，客户端无法按正确协议处理。本单元必须先补全内部传输格式，再放开统一发布。

本单元没有增加线程、数据库连接、表或客户端协议，也没有新增业务存储。Server 仍拥有 MessageRelay，各自的 Server strand 仍独占本地索引，订阅线程仍只提交本地投递。变化是这条通道完整保留已有通知帧的编号和正文。

## 2. PendingDelivery 已经具备需要的信息

现有 `MessageDispatcher.h` 定义如下，本次无需修改：

```cpp
struct PendingDelivery {
    std::int64_t recipient_id;
    protocol::Frame notification;
};
```

`recipient_id` 表示本次投递的目标账号，不一定等于消息正文里的接收人；同一个消息也可以向发送人的其他连接同步。`notification` 已同时拥有帧编号和正文，所以不需要增加通知类别枚举、业务注册表或为好友通知再建一条通道。

业务处理器负责决定通知谁、通知什么。`handle_submit_friend()` 首次创建申请后，为申请人和接收人分别生成 `2053`；`handle_decide_friend()` 首次改变申请终态后，为双方分别生成 `2073`。其中 `friend_request_json()` 按查看人填入对方用户名，因此同一申请的双方正文不完全相同。转发层必须按各条 PendingDelivery 原样传递，不能把其中一方的正文复制给所有用户。

## 3. 发布和接收都保留帧编号

`server/ChatServer/src/MessageRelay.cpp` 的 `publish()` 在原来的来源实例、目标账号和正文之外增加编号：

```cpp
const auto payload = nlohmann::json{
    {"source", instance_id_},
    {"user_id", delivery.recipient_id},
    {"notification_id", delivery.notification.id},
    {"body", delivery.notification.body}
}.dump();
```

调用者位于 LogicContext strand。`publish()` 在当前调用期间借用 delivery，把编号和正文序列化后同步执行 PUBLISH，不保存这个引用；发布异常仍只记录日志，不改变已完成的数据库业务。原频道 `uuchat:chat:message` 继续使用，各类业务共用频道，靠通知编号区分。

`body` 继续作为字符串传递。外层 JSON 会转义其中的引号，订阅端取回字符串时会还原它，转发层不需要再次解析或重新组织好友通知正文。

接收侧的 `consume()` 原本就会解析外层 JSON、过滤自身来源并检查目标账号和正文。现在增加对 `notification_id` 的整数类型和范围检查，随后还原：

```cpp
on_message_({
    input["user_id"].get<std::int64_t>(),
    {input["notification_id"].get<protocol::MessageId>(),
     input["body"].get<std::string>()}
});
```

新增的 `<limits>` 用来取得 `protocol::MessageId` 的上限。它是 `uint16_t`，合法通知编号为 `1～65535`；转换前排除 0、负值和越界值，避免编号被截断或让后续 ILV 编码失败。缺少编号的旧广播被忽略，不提供旧格式兼容，各 ChatServer 必须配套更新；新旧服务混跑也可能把好友正文误当作私聊。

## 4. route_delivery 统一处理业务投递

广播格式能够恢复任意帧后，`server/ChatServer/src/Server.cpp` 删除仅允许私聊的判断，函数变为：

```cpp
void Server::route_delivery(business::PendingDelivery delivery) {
    deliver_message(delivery);
    relay_->publish(delivery);
}
```

`deliver_message()` 按值接收一份副本，并把它移动捕获进 Server strand 的任务；`route_delivery()` 中的原对象仍可用于随后发布。这里的先后是“先提交本地任务，再执行 Redis 发布”，不保证本地 socket 已经写完。原线程边界保持不变：本地索引只在 Server strand 中查询，逐条 Session 的写队列仍由各自 strand 管理。

`Server.h` 的入口注释同步改为业务通知，区分 `route_delivery()` 的本地加跨服务职责和 `deliver_message()` 的仅本地职责；`MessageRelay.h` 的注释也明确传输完整通知帧，发布失败不改变业务结果。类名、构造参数和回调类型无需修改。

收到广播后仍走 Server 构造时绑定的回调，只调用 `deliver_message()`，不会再调用 `route_delivery()`。来源服务过滤自身广播，其他服务只向本地连接发送，避免重复本地投递和广播循环。`Session::dispatch_next()` 原来就遍历 `result.deliveries` 调用 `route_delivery()`，因此这次不需要修改 Session、Dispatcher 或好友 Store。

## 5. 以一次好友申请串起调用链

A 在服务 1 提交好友申请，逻辑线程在事务提交后返回确认帧 `2052`，以及分别给 A、B 的两条 `2053` 投递。每条动作进入 `route_delivery()`，服务 1 先提交本地投递，再把完整通知发布给 Redis。

服务 2 的订阅线程还原目标用户、编号 `2053` 和对应正文，再经回调提交到自己的 Server strand。Server 查询本地目标用户的所有连接，向各 Session 投递帧，最终通过原发送队列写出。客户端已有的 `2053` 处理器更新好友通知，不需要认识 Redis 或跨服务拓扑。

B 同意或拒绝时沿相同路径发送 `2073`。确认 `2072` 仍只返回本次请求所在的连接；双方其他连接依靠 `2073` 更新。同意后的 Qt 通知处理器还会触发原有好友列表查询。重复申请和重复处理是否产生通知，仍由业务返回的 `created`、`changed` 决定，转发层不重新判定数据库状态。

目前共用这条路径的通知是私聊同步 `2023`、好友申请 `2053`、好友处理结果 `2073`。未来业务只要已经具备“目标账号 + 通知帧”，即可生成 PendingDelivery 复用通道。在线状态变化 `2133` 依赖目标用户的订阅关系，由 Server 单独生成；它没有经过这条链路，也仍未解决跨服务在线状态汇总。

## 6. 实际验证和使用边界

MSVC Release ChatServer 构建通过。真实 MySQL、Redis、GateServer 和两个 ChatServer 联调，双方各有一条连接位于每个服务：申请和处理结果在 4 条连接上各到达一次，查看人对应的用户名正确，同意与拒绝均正常；重复申请、重复处理和冲突操作没有再次广播，私聊同步与重复请求行为保持正常，重新登录可查询申请终态。临时账号、关系、申请、消息、Token 和进程已清理，原服务状态已恢复。

客户端协议与处理器保持原样，本轮没有重新构建 Qt 或运行界面验收；客户端 README 仅更新功能与验证范围。单元 8 文档保留原单元背景，本单元说明后续扩展。

通用转发不增加可靠消费或送达确认。Pub/Sub 断线窗口仍可能丢失通知，消息和好友申请的持久记录仍通过现有查询恢复；在线位置登记和在线状态汇总留到后续单元。


## 7. 后续整理：在转发边界直接读写 JSON

当前广播沿用嵌套的 source/delivery 格式，字段与对象同名。按用户要求，删除独立转换文件、手写转换函数和类型映射宏；只在 MessageRelay 的发布和接收边界直接写出字段，不再把结构体直接交给 JSON 库转换。

publish() 用下面的 JSON 表达式读取 delivery 成员，最后 dump() 得到 Redis 所需的字符串：

```cpp
const auto payload = nlohmann::json{
    {"source", instance_id_},
    {"delivery", {
        {"recipient_id", delivery.recipient_id},
        {"notification", {
            {"id", delivery.notification.id},
            {"body", delivery.notification.body}
        }}
    }}
}.dump();
```

consume() 解析消息并跳过自身来源后，直接取字段构造原有 PendingDelivery：

```cpp
const auto& item = input.at("delivery");
const auto& notification = item.at("notification");
delivery = {item.at("recipient_id").get<std::int64_t>(),
    {notification.at("id").get<protocol::MessageId>(),
     notification.at("body").get<std::string>()}};
```

随后调用 `on_message_(std::move(delivery))`，继续复用 Server::deliver_message()。body 始终作为字符串原样传输，Relay 不解析业务正文。单条消息解析处保留 JSON 异常捕获，缺字段或无法转换的类型只丢弃本条，不触发 Redis 重连；没有额外范围校验。

MessageProtocol.h 和 MessageDispatcher.h 恢复为普通结构体定义，不再定义 JSON 转换。JSON 头文件由 MessageRelay.cpp 直接包含，ChatProtocol 的 PUBLIC JSON 头文件目录也随之删除。对象所有权、线程、广播格式和客户端协议保持原样。
本次 MSVC Release 的 ChatServer 与 ChatProtocolTest 构建通过；双 ChatServer 的私聊、好友申请、处理结果、重复请求和重登录读取终态复验通过。
