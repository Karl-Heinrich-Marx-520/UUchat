# 补充单元 16：私聊与好友申请的双方多连接同步

2026 年 11 月 16 日。阶段六已经验收并合入 `main`；本单元是在 `codex/multi-session-business-sync` 上完成的独立补充修复，业务提交为 `72f22ee`，用户于 2026 年 11 月 17 日验收。本文补充该提交的设计与源码讲解，不改阶段六出口的历史快照，也不启动阶段七。

## 1. 先定位原实现缺口，再确定修改顺序

假设账号 A 有 A1、A2 两条在线连接，账号 B 有 B1、B2 两条在线连接。A1 给 B 发消息后，原实现已经完成数据库保存，A1 收到 `2022` 保存确认，B1、B2 收到 `2023`；A2 没有收到任何消息变化，所以它的界面和本地 SQLite 都不会自动增加这条记录。它以后主动查历史能查到，不代表当前设备已经取得记录。

好友申请也存在同类缺口：A1 提交申请后收到 `2052`，它只用于提交结果提示；完整的 `2053` 只投给 B，因而 A1、A2 的“已发出申请”列表都不能立即显示新记录。相反，B 同意或拒绝之后的 `2073` 已经广播双方全部在线连接，并能触发好友列表更新，这条路径无需重做。

本次要修复的是“业务成功后通知谁，以及客户端怎样使用通知”。数据库只需保存一条消息或一条申请，既有在线索引也已经支持账号对应多个 Session。因此不增加消息副本表，不改 Session 构造函数，不增加连接池、线程或新的路由服务。

本文按代码依赖顺序讲解：先澄清投递数据结构，再修改消息保存后的投递，接着用同一结构补齐新申请投递，然后调整 Qt 信号声明、解帧调用点和页面合并，最后串起执行过程。相关业务改动在同一个提交中，下面是理解和实现这些改动的依赖顺序，不是新增多次提交的历史。

| 顺序 | 修改位置 | 这一处为下一步准备什么 |
|---|---|---|
| 1 | `MessageDispatcher.h` 的 `PendingDelivery` 注释 | 说明路由目标账号可以是消息发送人 |
| 2 | `MessageDispatcher.cpp::handle_send_message()` | 形成带双方身份、向双方投递的完整消息 |
| 3 | `MessageDispatcher.cpp::handle_submit_friend()` | 按双方查看方向构造新申请通知 |
| 4 | `chatconnection.h` 的消息信号 | 区分当前发送确认与账号消息同步 |
| 5 | `chatconnection.cpp::handle_frame()` | 从完整通知判断消息方向，发布同步信号 |
| 6 | `chatpage.cpp` 的信号连接和 `append_message()` | 合并缓存、不误改发送状态、按 ID 去重 |

源码链接：[MessageDispatcher.h](../../../server/ChatServer/include/MessageDispatcher.h)、[MessageDispatcher.cpp](../../../server/ChatServer/src/MessageDispatcher.cpp)、[chatconnection.h](../../../client/UUchat/chatconnection.h)、[chatconnection.cpp](../../../client/UUchat/chatconnection.cpp)、[chatpage.cpp](../../../client/UUchat/chatpage.cpp)。本文中的 Session、Server、LocalChatStore 和联系人页片段用于解释这些改动如何接入原流程，它们没有在本单元修改。

## 2. 第一处：先区分“消息接收人”和“通知目标账号”

### 2.1 原有结果结构已经能表达多个投递

从 `server/ChatServer/include/MessageDispatcher.h` 开始：

```cpp
struct PendingDelivery {
    // 在线路由目标账号；不一定是消息正文中的接收人，也可以是发送人。
    std::int64_t recipient_id;
    protocol::Frame notification;
};

struct DispatchResult {
    protocol::Frame response;
    std::optional<std::int64_t> authenticated_user_id;
    std::vector<PendingDelivery> deliveries;
};
```

本次只新增 `PendingDelivery::recipient_id` 的注释，没有新增字段。`response` 是当前请求的响应，返回发起请求的 Session；`authenticated_user_id` 仅在认证成功时要求 Session 绑定身份；`deliveries` 是业务变化要发给哪些账号的通知列表。消息发送与好友申请不修改认证身份，因此该成员保持 `std::nullopt`。

原实现的问题不是 `deliveries` 放不下多个目标，而是消息和新申请只放入了一个目标。处理申请终态的代码早已在这里放入两个动作，因此本次直接使用已有结构。

`PendingDelivery::recipient_id` 表示“谁接收这份通知”。对于 A 发给 B 的私聊，两个动作应当是：

| 动作 | 路由目标 `delivery.recipient_id` | 消息正文 `sender_id` | 消息正文 `recipient_id` |
|---|---|---|---|
| 告知 B 的设备 | B | A | B |
| 同步给 A 的设备 | A | A | B |

同一个单词出现在两个层次，但作用不同。给 A2 同步 A→B 的消息时，只改变在线路由目标，不能把正文改成 A→A。新增注释是为了让后续构造两个动作的含义清楚，并没有更改索引的键或字段类型。

### 2.2 所有权和线程边界继续沿用

`protocol::Frame` 自己拥有消息正文字符串，`PendingDelivery` 又拥有 Frame，因而通知可以随异步任务移动，不依赖业务函数中的局部 JSON 对象或输入引用继续存活。Dispatcher 不持有目标 Session，也不直接读取在线索引。

对象关系保持为：main 拥有 Router 和 Server；Router 拥有多个 LogicContext；每个 Context 拥有本组存储和 Dispatcher；Server 拥有 Session 所有权表与在线索引；各 Session 拥有自己的接收、请求和发送状态。Qt 的连接对象、页面和 SQLite 操作仍在 UI 线程。修改只是让 Dispatcher 返回更多投递目标，不改变上述归属。

这个边界决定了下一步应修改 Dispatcher 的返回结果，而不是在业务函数里查找 socket 或给在线表加锁。

## 3. 第二处：消息保存路径从“通知 B”改为“同步双方”

### 3.1 从原入口确认身份和数据从哪里来

`MessageDispatcher::dispatch()` 在认证检查后，遇到发送请求调用：

```cpp
return handle_send_message(request, *user_id, messages_);
```

这里 `user_id` 是 Session 复制给逻辑任务的认证身份，`messages_` 是当前 Context 的 MessageStore 引用。`handle_send_message()` 仍只从请求 JSON 提取 `recipient_id` 和 `text`，并验证正 int64 接收人和非空字符串。客户端即使附带 `sender_id`，也不能替代 `*user_id`。

这部分入口没有修改，却是双方同步的前提：通知中的发送人必须来自已经认证的身份，否则广播到本人设备也无法证明内容属于本人。

### 3.2 先扩展保存前的大小检查

原代码只保证一条消息能装入收件页、历史页和最近会话页。现在 `2023` 需要增加 `recipient_id`，所以先在写库之前补上完整通知的字节检查：

```cpp
const auto recipient_id = input["recipient_id"].get<std::int64_t>();
const auto& text = input["text"].get_ref<const std::string&>();
const auto largest_id = std::numeric_limits<std::int64_t>::max();

if (nlohmann::json{{"message_id", largest_id}, {"sender_id", sender_id},
                    {"recipient_id", recipient_id}, {"text", text}}.dump().size()
        > protocol::kMaxBodyLength
    || /* 原有收件、历史、最近会话单条页的大小检查 */) {
    return {error_response(request.id, ErrorCode::response_too_large,
                           "message too large for read response"), std::nullopt};
}
```

上面省略的是没有删除的三种页面检查，实际源码仍完整保留。`text` 借用局部 JSON 的字符串，本函数结束前有效；后续序列化得到的是拥有数据的字符串，不会把这份引用交给异步发送。

此时数据库还没有分配消息 ID，因此用最大 int64 预留最长 ID 表示，发送人和接收人则用本次实际值。`.dump().size()` 计算序列化后字符串的字节数，包括 JSON 键、引号、转义和 UTF-8 正文，不能用用户看到的字符数代替。1024 字节是 ILV 正文上限，不包含 4 字节帧头。

超限时仍返回 `2099`，错误码 `1004`；错误文字沿用原实现，并没有为推送另加一套错误码。把检查放在保存之前，是为了保证接受一条消息时，它能够进入现有读取页，也能够编码成新的完整推送。

这一步准备好了协议边界，接下来才能安全扩展成功路径的正文。

### 3.3 保留数据库成功边界，不重复保存消息

第 3 步仍是：

```cpp
message_id = messages.save_message(sender_id, recipient_id, text);
```

现有 `MessageStore::save_message()` 通过 `WriteTransaction` 锁相关账号、插入消息、取得自增 ID，再 `commit()`，最后返回 ID。这里复用的是阶段六已有事务设计，不是本单元新加的 SQL。目标不存在返回空 optional，数据库错误在业务边界转换为错误响应，两者都不会进入成功投递代码。

因此后面出现两份 `PendingDelivery` 只表示两次账号通知，数据库仍只有一条消息。消息 ID 是双方窗口和 SQLite 去重的共同标识；这里没有使用 Session UUID 代替消息 ID。

### 3.4 再扩展通知正文，保留当前请求确认

原 `2023` 只有 `message_id/sender_id/text`，接收方客户端默认“我就是接收人”。加入发送方设备后，这个前提不成立，必须把消息本身的接收人写进正文：

```cpp
protocol::Frame response{kSendMessageResponse, nlohmann::json{
    {"error", 0}, {"msg", "saved"}, {"message_id", *message_id},
}.dump()};
protocol::Frame notification{kMessageNotification, nlohmann::json{
    {"message_id", *message_id}, {"sender_id", sender_id},
    {"recipient_id", recipient_id}, {"text", text},
}.dump()};
```

`response` 仍是 `2022`，只属于当前发送操作。它可以不重复携带正文，因为 A1 已保存待发送内容；A2 没有这个请求上下文，所以不能把 `2022` 直接广播给 A2，必须发送独立、完整的 `2023`。

`notification` 是 `2023`，表明数据库已经保存的某条消息发生了在线同步；它不承诺对方设备已经收到，也不是已读回执。

### 3.5 最后把一个投递动作扩展成两个

原成功返回值直接构造一条以 B 为目标的动作，现在需要先建立可追加的结果：

```cpp
DispatchResult result{std::move(response), std::nullopt,
                      {PendingDelivery{recipient_id, notification}}};
if (sender_id != recipient_id) {
    result.deliveries.push_back(PendingDelivery{sender_id, std::move(notification)});
}
return result;
```

第一行按 `DispatchResult` 的成员顺序初始化：把当前确认转交给 `response` 成员，身份变化为空，投递列表先装入 B 的动作。此处 `notification` 是左值，第一份动作取得独立的帧数据，局部变量仍可用于建立下一份。

`sender_id != recipient_id` 时再追加 A 的动作，`std::move(notification)` 允许第二份动作接走局部帧的内容。此后本函数不再读取这个局部帧。这里的设计目的是让每份异步投递拥有数据，并不意味着整个列表构造没有任何复制。

给自己发消息时 A 与 B 是同一账号。Server 已会向该账号全部连接广播一次，如果还追加第二个相同目标，每个 Session 就会收到两份相同推送。因此这个判断消除的是重复目标，不是禁止给自己发消息。

结果中现在有当前响应和双方投递，下面先让好友申请也形成同样的返回结构，再看共同的异步执行路径。

## 4. 第三处：新好友申请按双方查看方向生成投递

### 4.1 创建与重复提交要先由存储区分

`MessageDispatcher.cpp::handle_submit_friend()` 前 3 步保持原流程：申请人取 Session 身份，从 JSON 读取对方 `peer_id` 和验证消息，禁止申请本人，验证消息上限为 256 个 UTF-8 字节，再检查单条申请读取页大小，最后调用 `friends.submit_request()`。

现有 `FriendStore::submit_request()` 在事务中锁双方账号，先查询同方向申请。已有记录就提交并返回 `created=false`，新建则插入、回查完整字段、提交，再返回 `created=true`。回查提供数据库时间与双方用户名，不需要根据客户端输入伪造通知资料。

因此本单元只修改第 4 步：拿到存储结果后，怎样使用 `created` 和完整记录生成投递。

### 4.2 保留 2052，将首次创建的 2053 从单方扩展为双方

```cpp
const auto& saved = application->application;
DispatchResult result{{kSubmitFriendResponse, nlohmann::json{
    {"error", 0}, {"msg", "ok"}, {"application_id", saved.id},
    {"peer_id", peer_id}, {"status", saved.status},
}.dump()}, std::nullopt};
if (application->created) {
    for (const auto user_id : {requester_id, peer_id}) {
        result.deliveries.push_back(PendingDelivery{
            user_id, {kFriendRequestNotification,
                      friend_request_json(saved, user_id).dump()}});
    }
}
return result;
```

`saved` 引用本函数持有的存储返回对象，只在本函数里使用；每次 `.dump()` 都生成独立字符串，返回的动作不借用 `saved`。结果初始化只提供前两个成员时，剩余的 `deliveries` 默认构造为空列表，循环随后逐个追加。

A1 仍独自收到 `2052`，用来结束当前申请提交；新建时 A 和 B 分别收到完整的 `2053`。这里无需再判断两者是否相等，因为前面已经拒绝申请本人。

`created=false` 时没有广播：重复提交不是新的申请事件，不重置验证消息和终态，也不会制造重复通知。若某设备此前漏过通知，重复提交的简短确认并不保证恢复完整列表，它仍可通过查询读取记录，这是当前行为边界。

### 4.3 为什么两份申请正文不能直接复制

私聊的双方 ID 和正文对两个查看人相同，申请中的 `username` 却约定表示“查看人的对方”。现有序列化函数已经表达这个规则：

```cpp
{"username", viewer_id == application.requester_id
    ? application.recipient_username : application.username}
```

数据库返回结构的 `username` 是申请人名字，`recipient_username` 是接收人名字。循环第一次以 A 为查看人，返回 B 的名字；第二次以 B 为查看人，返回 A 的名字。申请 ID、双方 ID、验证消息、状态和创建时间仍指向同一条记录。

如果复制给 B 的正文再投给 A，A 的通知卡片会把自己当成对方显示。因此本次复用 `friend_request_json(saved, user_id)` 为两个目标分别序列化，而不是仅增加一个相同帧。

## 5. 两条服务端改动怎样进入原有异步路径

本节代码没有修改，但它解释了为什么只扩展 `deliveries` 就能覆盖全部连接。沿 [Session.cpp](../../../server/ChatServer/src/Session.cpp) 的 `dispatch_next()` 阅读：

```cpp
auto request = std::move(request_queue_.front());
request_queue_.pop();
processing_ = true;
const auto user_id = user_id_;
const auto executor = strand_;
auto& logic = logic_router_.next();
```

上述语句在发起 Session 的 strand 中执行，先取队首并标记业务在途，再复制当前身份，选一个 Context。随后 post 到该 Context 的 strand，调用 `logic.dispatch(request, user_id)`，因此 MySQL 访问发生在逻辑 worker 中；不同 Context 可并行，本组资源串行。

业务返回后的实际代码先提交投递动作，再提交当前响应：

```cpp
auto result = logic.dispatch(request, user_id);
for (auto& delivery : result.deliveries) {
    server.deliver_message(std::move(delivery));
}
result.deliveries.clear();
boost::asio::post(executor, /* 应用结果、发送当前响应、推进请求队列 */);
```

这里 `server.deliver_message()` 是异步入口，并没有在逻辑线程直接访问在线表。[Server.cpp](../../../server/ChatServer/src/Server.cpp) 内部继续执行：

```cpp
asio::post(strand_, [this, delivery = std::move(delivery)] {
    const auto [first, last] = online_sessions_.equal_range(delivery.recipient_id);
    for (auto entry = first; entry != last; ++entry) {
        sessions_.at(entry->second)->deliver(delivery.notification);
    }
});
```

`equal_range()` 在账号到 Session UUID 的 multimap 中取得该账号的全部在线项，再用 UUID 在所有权表查到具体 Session。业务动作只需一个账号目标，Server 已负责展开成 A1、A2 或 B1、B2；不需要 Dispatcher 枚举连接。

`Session::deliver(protocol::Frame notification)` 按值接收帧，每个目标 Session 得到自己的副本，再移动捕获到该 Session strand 的 lambda。`shared_from_this()` 保持 Session 活到回调执行，回调检查停止状态后调用 `send()`；`send()` 编码入发送队列，队列保持发送内存，`writing_` 保证只启动一条在途写。main 保持 Server、Router 存活，原有 work guard 支持业务往返正常收尾。

投递动作先提交不等于通知字节一定先到 A1。Server strand 与 A1 strand 是不同执行序列，当前响应也会单独回 A1 strand；即使最后共用 A1 的发送队列，两条路径谁先入队仍可能不同。不能靠“服务器先调用哪个 post”来要求客户端固定先收到 `2022` 或 `2023`。

这里还保留一个重要行为：已经提交的通知先交给 Server，再检查发起 Session 是否停止；A1 断开只会丢弃自己的响应，不撤销已经保存的消息或阻止向其他仍在线连接投递。在线索引中没有目标则当次不投递，后续恢复继续依赖查询。

这就引出了客户端必须同时解决的两个问题：知道消息属于哪个方向，以及允许响应和通知以任意顺序到达。

## 6. 第四处：先修改 Qt 信号声明，区分操作与数据

`client/UUchat/chatconnection.h` 原来声明：

```cpp
void message_saved(const ChatMessage& message);
void message_received(const ChatMessage& message);
```

`message_saved` 由 `2022` 发出，页面会结束发送等待、清输入框；`message_received` 原先只表示对方发给自己的推送。现在本人其他设备发出的消息也会到来，继续使用“收到消息”的单向语义容易把方向和操作混在一起。

本单元改为：

```cpp
// 2022 确认当前发送；2023 只同步完整消息，不改变在途发送状态。
void message_saved(const ChatMessage& message);
void message_synced(const ChatMessage& message);
```

这里是重命名原实时信号，不是同时保留两个实时入口。`ChatMessage` 的字段、两种状态、构造函数和成员布局都不变。必须配套修改 `.cpp` 中的 `emit` 和 ChatPage 的 `connect`，才能形成完整调用链。

信号都在 Qt UI 线程发出，页面也在该线程，当前默认连接直接执行槽。传入的 `const ChatMessage&` 在这次调用期间有效，页面将数据复制到自己的消息容器，SQLite 在调用中完成保存，不保存指向局部消息的引用；这里没有新增 Qt 后台线程。

## 7. 第五处：解帧时根据完整身份构造同步消息

### 7.1 原接收分支为什么必须重写

旧 `handle_frame()` 构造推送消息时把当前用户当作接收人，并固定标记 Received：

```cpp
// 原实现的核心假设：通知一定发给消息接收人。
ChatMessage{message_id, sender_id, user_id_, text, ChatMessage::Status::Received};
```

在 B1 中这样得到 A→B，刚好正确；在 A2 中则变成 A→A，并按 Received 放进与 A 的会话。这说明“服务端多投给 A 一个动作”不足以完成修复，必须同时消费新增的 `recipient_id`。

网络读取仍由原 `readyRead → read_frames() → handle_frame()` 负责；半帧、多帧、JSON 解码机制没有变化，只修改 `2023` 的正文解释。

### 7.2 先判断协议类型，再校验双方身份

```cpp
if (is_authenticated() && id == kMessageNotification) {
    const auto sender = response.value("sender_id").toInteger();
    const auto recipient = response.value("recipient_id").toInteger();
    if (response.value("message_id").toInteger() <= 0 || sender <= 0 || recipient <= 0
        || (sender != user_id_ && recipient != user_id_)
        || !response.value("text").isString()) {
        fail(tr("ChatServer 返回了非法消息同步通知。"));
        return;
    }
    // 接下来构造消息并发出同步信号。
}
```

原实现把字段条件和外层类型判断放在一起；现在先进入已认证的 `2023` 分支，再集中判断字段。消息 ID 和双方 ID 必须为正，当前账号必须参与这条消息，正文必须为字符串。非法通知明确调用既有 `fail()` 结束连接，不让它误落入其他业务分支。

`2023` 本来就不带 `error` 字段，所以该分支也不依赖 `error==0`。新客户端要求正文含接收人 ID，旧服务端没有该字段时转换结果为 0，会触发非法通知；服务端与 Qt 需要配套更新，本次没有增加旧协议兼容层。

### 7.3 方向来自发送人，不能来自通知目标

```cpp
const ChatMessage message{
    response.value("message_id").toInteger(), sender, recipient,
    response.value("text").toString(), sender == user_id_
        ? ChatMessage::Status::Saved : ChatMessage::Status::Received};
emit message_synced(message);
```

在 A1、A2 上 `sender==user_id_`，得到 Saved；在 B1、B2 上得到 Received。自己给自己发消息时也优先判为 Saved，与原有 SQLite 恢复逻辑一致。后面页面正是使用这个状态选择对方 ID、消息气泡方向和未读规则。

需要区别模型状态和请求状态：`send_message()` 在真正得到服务端 ID 之前，也会创建一个 `id=0、status=Saved` 的本地待发送对象。因此不能单凭枚举 Saved 断言已经落库；这里的同步消息同时带有已验证的正 `message_id`，才表示已有服务端记录。Saved 仍不表示已送达或已读。

### 7.4 保留 2022 的作用，不让同步消费 pending_message_

原 `send_message()` 会保存当前请求上下文：

```cpp
pending_message_ = ChatMessage{0, user_id_, recipient_id, text,
                              ChatMessage::Status::Saved};
```

因为 `2022` 只有消息 ID，不含完整正文，确认到来后仍依赖这个对象：

```cpp
auto message = *pending_message_;
message.id = response.value("message_id").toInteger();
pending_message_.reset();
emit message_saved(message);
```

这条确认分支没有修改。一次只等待一条发送结果的约定也保留，只有确认或原有失败、断线路径清理当前请求。

相反，`2023` 不读取、不清除 `pending_message_`。A2 可能正在等消息 N 的确认，此时收到 A1 发出的消息 M；M 和 N 是两条不同记录，M 已保存的事实不能证明 N 的结果。即使 A2 收到的是 N 自己的同步，也继续等待 `2022`，避免把同步事件当作请求匹配机制。

信号职责明确之后，下一步才能在页面中安全地合并本人消息而不改变输入状态。

## 8. 第六处：页面分别处理确认和同步，复用缓存入口

### 8.1 发送确认回调保持原逻辑

`ChatPage` 构造函数中原有确认连接继续保留：

```cpp
connect(connection_, &ChatConnection::message_saved, this,
        [this](const ChatMessage& message) {
    sending_ = false;
    append_message(message, false, cache_messages({message}));
    sort_conversations();
    composer_->clear();
    feedback_->setText(tr("已保存 · 尚无送达确认"));
    update_controls();
});
```

`pending_message_` 属于 ChatConnection，`sending_` 属于 ChatPage，二者各有职责：前者保存网络请求上下文，后者控制界面能否再发和切换会话。点击发送时页面先置 `sending_=true`，禁用相应操作，确认到来才解除等待并清正文。

把整个同步路径接到 `message_saved` 会破坏这个约定：A2 只要收到 A1 的一条同步，就会执行 `sending_=false` 和 `composer_->clear()`。所以本次不复用确认回调。

### 8.2 原实时连接改接 message_synced

```cpp
connect(connection_, &ChatConnection::message_synced, this,
        [this](const ChatMessage& message) {
    if (append_message(message, false, cache_messages({message}))) {
        feedback_->setText(message.status == ChatMessage::Status::Saved
            ? tr("已同步本人发出的消息")
            : tr("收到 %1 的新消息").arg(peer_name(message.sender_id)));
    }
    sort_conversations();
});
```

按这条语句的求值关系，必须先调用 `cache_messages({message})`，得到观察时间后，才能调用外层 `append_message()`。该函数成功插入新 ID 时返回 true，页面才显示一次同步提示；重复 ID 不重复提示，之后仍按原规则整理会话顺序。

这个回调没有赋值 `sending_`，没有清理输入框，也没有消费待发送对象。A2 正在另一会话写草稿时，可以后台出现与 B 的最新消息，而当前编辑内容保持原样。

原 `sort_conversations()` 会保存当前选中项，用 `QSignalBlocker` 屏蔽移除、重新插入列表项时的临时选择事件，再恢复原项。否则排序引发的 `select_conversation()` 可能先保存、后加载错误草稿。因此“同步不丢草稿”既依赖本次不清输入框，也依赖这一原有排序行为。

### 8.3 先缓存再展示的失败边界没有改变

原 `cache_messages()` 记录本次观察时间，调用 `local_store_.save_messages()`，失败时显示本地保存提示，但仍返回时间，让内存消息继续合并；本地缓存故障不会把服务端已提交的消息改成发送失败。

原 LocalChatStore 以消息 ID 为主键，执行：

```sql
INSERT INTO messages(message_id,sender_id,recipient_id,text,observed_at)
VALUES(?,?,?,?,?) ON CONFLICT(message_id) DO NOTHING
```

所以确认和同步即使都走缓存入口，同一 ID 仍只保留一行和首次缓存时间。本次不改 SQLite 表和存储类，只让新方向的推送进入已有入口。不同设备或不同程序目录的缓存分别写入；同一程序目录的同账号进程可能使用同一账号文件，不能把“多个进程”一概说成“多个不同文件”。

## 9. 第七处：统一按消息 ID 去重，完成双来源合并

### 9.1 为什么原来的去重条件不够清楚

`ChatPage::append_message()` 原先允许 Saved 消息覆盖已有记录：

```cpp
if (!inserted && (historical || message.status == ChatMessage::Status::Received)) {
    return false;
}
if (inserted) {
    messages.insert(existing, message);
} else {
    *existing = message;
}
```

这套逻辑主要面向原先的确认、收件和历史合并。现在同一个 Saved 消息必然可能同时从确认与同步到达，继续覆盖同一条记录没有新增业务作用，还会让后续重复处理与首次插入混在一起。

本单元的消息没有编辑、撤回或版本号，同一正消息 ID 对应同一条已保存记录，因此统一采用“已有 ID 就不再插入或覆盖”。

### 9.2 沿新代码看会话、查找位置与数据变化

```cpp
const auto peer_id = message.status == ChatMessage::Status::Saved
    ? message.recipient_id : message.sender_id;
auto& messages = conversations_[peer_id].messages;
const auto existing = std::lower_bound(messages.begin(), messages.end(), message.id,
    [](const ChatMessage& entry, qint64 id) { return entry.id < id; });
const bool inserted = existing == messages.end() || existing->id != message.id;
if (!inserted) {
    return false;
}
const bool latest = messages.isEmpty() || message.id >= messages.back().id;
messages.insert(existing, message);
```

第一行使用第 7 节构造好的方向：A2 将 Saved 放到 `recipient_id=B` 的会话，B2 将 Received 放到 `sender_id=A` 的会话。`conversations_[peer_id]` 取得或建立该会话，`messages` 借用其有序容器。

`lower_bound()` 找到第一个 ID 不小于本条 ID 的位置；当前位置等于本条 ID 就是重复，否则此处正好是插入点。重复时提前返回，调用者仍可执行发送确认的其他操作，但消息容器、摘要、时间和未读不再变化。

`latest` 在插入前计算，防止旧消息被错误视为最新摘要；插入使用找到的位置，使消息保持 ID 升序。原先覆盖已有元素的 `else` 分支随之删除。后续 `inserted` 此时必为 true，但源码保留原有部分条件表达，没有借本次修复重写整个函数。

### 9.3 后续摘要、未读、阅读位置为什么仍正确

成功插入后，原逻辑仅在新消息属于最新记录时更新时间，摘要始终取 `messages.back()`，而不是无条件使用本次正文，因此旧历史或较晚到达的较小 ID 不会覆盖最新摘要。未读条件仍是：

```cpp
if (inserted && !historical && current_peer_ != peer_id
    && message.status == ChatMessage::Status::Received) ++conversation.unread;
```

A2 的同步消息为 Saved，不满足最后一个条件；B2 正在别的会话时则增加未读。重复 ID 已经提前返回，不会重复累计。正在阅读当前会话时沿用原渲染与滚动位置逻辑，历史批量合并也继续走原 `historical` 分支。

当客户端当前完全没有选中会话时，原实现仍可能自动选择首条非历史消息对应会话；本次不清草稿、不抢已有选择的含义，是保持用户已经在编辑或阅读的会话，不是取消已有空态选中行为。

### 9.4 用两种到达顺序检查职责是否闭合

| 到达顺序 | 第一次处理 | 第二次处理 | 最终状态 |
|---|---|---|---|
| A1 先收到 `2022`，再收到 `2023` | 确认补 ID、清在途、缓存插入、解除等待并清输入框 | 同步缓存去重、内存去重 | 1 条气泡、1 条缓存记录 |
| A1 先收到 `2023`，再收到 `2022` | 同步缓存插入，不解除发送等待 | 确认仍清在途、解除等待并清输入框，消息合并去重 | 1 条气泡、1 条缓存记录 |
| A2 正等自己的 N 确认，收到 A1 的 M 同步 | 只插入 M 和缓存 | 以后由 N 的 `2022` 完成本次发送 | M 不会误确认 N |

去重只控制消息数据，不控制当前操作是否完成。特别是 `append_message()` 返回 false 时，确认回调仍继续执行后面的 `composer_->clear()` 与 `update_controls()`，所以“推送先插入了”不会导致发送按钮永远停在等待状态。

同样，推送已经可见也不改变原来的断线边界：连接在确认前断开时，当前请求仍可能标记结果未知。本次没有新增发送幂等键或通过推送推断确认的机制。

## 10. 好友申请为什么无需再改 Qt 页面

服务端新增了发给 A 的 `2053`，Qt 的申请模型和入口早已支持两个方向。原处理链为：

```text
2053 → ChatConnection::handle_frame()
     → parse_friend_application()
     → friend_application_received(application)
     → MainWindow 中已有 connect
     → ContactsPage::upsert_application(application)
```

`parse_friend_application()` 校验申请 ID、双方正用户 ID、当前账号参与关系，以及名字、验证消息、时间和状态字段；有效记录转换为拥有字符串数据的 `FriendApplication`。这次没有新增该函数或信号。

`upsert_application()` 先按申请 ID 查已有列表项；不存在则按 ID 倒序插入，存在则更新同一行。然后以 `application.requester_id == user_id_` 判断 outgoing，并以相反一方的用户 ID 显示头像、名称和方向：A1、A2 显示“我发出的申请”，B1、B2 显示“收到的申请”。只有 `!outgoing && status==pending` 时创建同意、拒绝按钮，所以给 A 增加推送不会让 A 获得处理自己申请的 UI。

该函数还保留终态保护：

```cpp
if (item->data(Qt::UserRole + 2).toString() != "pending"
    && application.status == "pending") return;
```

例如 B1 很快同意，A2 先收到 accepted 的 `2073`，后来才收到 pending 的旧查询页或创建通知，旧 pending 就被忽略，不会把状态改回等待。重复 ID 也不会多生成一张申请卡片。

申请的操作确认仍独立：`2052` 清 `pending_friend_peer_` 并发出 `friend_request_submitted`，只更新提交提示；`2053` 不完成当前提交操作。处理结果的 `2072/2073` 继续合并完整终态，accepted 触发 `sync_friend_list()`。这套既有方向、去重和终态规则正好能承接双方创建通知，所以不需要修改 MainWindow、ContactsPage 或再增加一套 Qt 申请处理代码。

## 11. 回到完整流程：新增了什么，复用了什么

以 A1 发送给 B 为例，按实际运行顺序可以复述为：

1. A1 保存本次待发送内容，通过 `2021` 发起请求，页面进入等待状态；服务端 Session 解帧并取请求队首，复制认证身份，Router 选择 Context。
2. Context strand 中的 Dispatcher 校验完整推送及读取页大小，调用本组 MessageStore；事务只保存 1 条消息，提交后返回正消息 ID。
3. Dispatcher 构造 A1 的 `2022`，以及目标为 B 和 A 的两份完整 `2023`。Session 的逻辑回调先提交投递动作，再将响应 post 回自己的 strand。
4. Server strand 将账号目标展开为各自全部在线 Session，各目标 strand 将帧排入发送队列；当前响应也进入 A1 的发送队列，二者先后由实际调度决定。
5. 每个 Qt 收到 `2023` 后按自己的身份构造 Saved 或 Received，写本账号 SQLite、按 ID 合并、更新摘要与必要未读；A1 收到 `2022` 后独立完成当前发送。通知和确认无论谁先到，都只有 1 条消息记录。

A1 提交新申请时，第 2 步换成 FriendStore 返回完整申请与 `created`，第 3 步换成 `2052` 与按双方查看人构造的 `2053`，Qt 最终进入原有申请合并入口。后续 `2073` 继续承担双方终态同步。

因此本单元的架构变化是：Dispatcher 从只产生接收方创建事件，扩展为向双方产生创建或消息保存事件；ChatConnection 将实时信号解释为账号消息同步；ChatPage 将操作完成与数据合并分开。Context、Server、Session、SQLite 的所有权与线程边界、好友终态处理均沿用原实现。

README、文档索引和 AGENTS.md 中的配套修改，只更新当前行为、学习入口和待验收状态，没有引入新的运行时调用。阶段六出口仍记录阶段验收时的事实，不用新功能倒改历史。

## 12. 验证结论与使用边界

业务实现时已记录：MSVC Release ChatServer 与正式 Qt 构建通过，4 个独立 Qt 进程连接真实服务，验证消息双方多连接同步、4 份独立 SQLite 缓存、草稿与未读、确认和推送两种顺序、同步不误结束另一条在途发送、给自己发送不重复，以及申请创建、后续终态和好友列表的四端更新；截图已检查，临时数据、Token 和测试进程已清理，原有服务状态已恢复。本次只补充讲解并复核源码及已有结果，没有重新构建或重跑业务联调。

新版 ChatServer 与 Qt 需要配套更新。在线通知仍是一次投递，没有送达确认或后台重试；未在线设备不会因此获得新的持久化同步游标。收件补读只覆盖收到的消息，最近会话只携带每个对方最后一条消息，完整缺失历史仍需查询。本地缓存取得了哪些记录，就保存哪些记录，不能据此声称缓存包含全量历史。

服务端保留期限、端到端加密、消息编辑和多 ChatServer 路由不属于本单元。用户于 2026 年 11 月 17 日验收本补充单元并授权进入阶段七，补充分支随后按流程合入 `main`。后续 `WriteTransaction` 局部修订将锁账号 SQL 收入事务类，最终使用固定 SQL 与 `with_params()`，`lock_users()` 只接收两个用户 ID；事务顺序不变。
