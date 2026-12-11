# 阶段七单元 6：私聊消息发送幂等

阶段七单元 6 的目标是让一次私聊发送在客户端重试后只对应一条数据库消息，同时保持原来的“保存成功确认”和在线推送语义。最终实现经历了 3 个提交：`3ad6d99` 完成核心功能，`d0c47c2` 把请求 ID 合并进初始建表脚本，`a84624d` 将字段改为不可空并删除 `005` 迁移文件。下面按最终代码的依赖顺序讲解。

## 1. 数据库先定义幂等身份

最终消息表在 `server/common/mysql/schema/002_messages.sql:4` 定义。关键字段和索引是：

```sql
request_id CHAR(36) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
UNIQUE KEY uq_messages_sender_request (sender_id, request_id),
```

`request_id` 不可空，表示每一行消息都必须携带一个请求标识。唯一索引包含 `sender_id`，所以幂等范围是“同一个发送者的同一个请求 ID”。A、B 两个不同用户可以各自使用同一个 UUID，互不冲突；但 A 使用过一次的 UUID 不能再对应第二条消息。

选择 `CHAR(36)` 是因为 Qt 使用标准 UUID 的无花括号文本形式，例如 `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`，长度固定为 36。使用 ASCII 和二进制排序规则，可以避免大小写折叠或其他字符排序规则改变请求标识。用户主动再次发送相同文字时会生成新的 UUID，所以仍被视为两条不同消息。

数据库唯一索引是最后一道约束。即使以后某个调用路径遗漏了应用层检查，数据库也不会保存两条具有相同 `(sender_id, request_id)` 的记录。

## 2. MessageStore 增加结果类型和查询语句

`server/ChatServer/include/MessageStore.h` 新增 `SaveMessageResult`，它把一次保存可能产生的三种已知结果明确表示出来：

```cpp
struct SaveMessageResult {
    std::int64_t id;
    bool created;
    bool conflict;
};
```

三种组合分别是：

- `{id, true, false}`：本次新建消息。
- `{id, false, false}`：请求已经保存，本次是内容一致的重复请求。
- `{id, false, true}`：请求 ID 指向的原消息使用了不同接收人或正文。

`save_message()` 原来只返回 `optional<int64_t>`，无法区分“首次保存”和“重复确认”，因此返回值改为 `optional<SaveMessageResult>`。最外层仍使用 `optional`，因为 `nullopt` 还有独立含义：发送方或接收方账号不存在。

`MessageStore` 新增成员：

```cpp
boost::mysql::statement select_message_request_;
```

并在 `prepare_statements()` 中准备：

```sql
SELECT id, recipient_id, body
FROM messages
WHERE sender_id = ? AND request_id = ?
```

查询条件不包含接收人，因为需要先按照“发送者 + 请求 ID”找到原记录，再比较它原来的接收人和正文。如果查询直接带接收人，就无法区分“请求用于另一个有效接收人”和“请求完全不存在”。

INSERT 也扩展为四列：

```sql
INSERT INTO messages (sender_id, recipient_id, body, request_id)
VALUES (?, ?, ?, ?)
```

`MessageStore` 的语句会在 MySQL 连接首次建立以及单元 5 的断线重建后重新准备，因为预处理语句句柄属于创建它的数据库会话。

## 3. save_message() 在一个事务内完成查重和插入

实际流程位于 `server/ChatServer/src/MessageStore.cpp:45`。

首先创建 `WriteTransaction`：

```cpp
WriteTransaction transaction(connection_);
if (!transaction.lock_users(sender_id, recipient_id)) {
    return std::nullopt;
}
```

`lock_users()` 按用户 ID 顺序锁定双方账号行，同时检查双方是否存在。锁会保持到提交或回滚。这里锁发送者尤其关键：同一个发送者的重复请求即使被分配到两个 LogicContext、使用两条 MySQL 连接，也会在发送者账号行上串行，不会同时越过后续查重。

锁定成功后在同一个事务中查询原请求：

```cpp
database.execute(
    select_message_request_.bind(sender_id, std::string(request_id)),
    result);
```

如果找到记录，就读取原消息 ID、接收人和正文，并构造：

```cpp
const SaveMessageResult previous{
    row.at(0).as_int64(),
    false,
    row.at(1).as_int64() != recipient_id || row.at(2).as_string() != text,
};
transaction.commit();
return previous;
```

接收人和正文都相同，返回原消息 ID，`created=false`、`conflict=false`。接收人或正文有一个不同，返回原消息 ID，但 `conflict=true`。读取后仍调用 `commit()`，目的不是修改数据，而是正常结束事务并释放账号锁。

没有找到原记录时，代码执行 INSERT：

```cpp
database.execute(
    insert_message_.bind(sender_id, recipient_id, std::string(text),
                         std::string(request_id)),
    result);
const auto message_id = static_cast<std::int64_t>(result.last_insert_id());
transaction.commit();
return SaveMessageResult{message_id, true, false};
```

消息 ID 由 MySQL 自增分配。只有在 COMMIT 成功后，调用方才会得到 `created=true`。

这里同时使用应用层查询和数据库唯一索引：应用层查询负责比较原内容并返回原消息 ID；唯一索引负责保证数据库最终不会出现重复记录。账号锁则让“查询、判断、插入”这一组操作对同一发送者保持串行。

## 4. 分发器校验请求 ID 并解释保存结果

`MessageDispatcher.h` 新增错误码：

```cpp
message_request_conflict = 1015,
```

`handle_send_message()` 在解析 JSON 后要求：

```cpp
input.contains("request_id")
&& input["request_id"].is_string()
&& request_id.size() == 36
```

随后检查字符只包含小写 `0-9`、`a-f` 和连字符。Qt 生成的标准 UUID 满足这个范围。服务端目前只检查长度和字符集合，没有额外检查连字符是否位于标准 UUID 的三个固定位置。

分发器把结果映射为不同响应：

```cpp
const auto saved = messages.save_message(
    sender_id, recipient_id, text, request_id);

if (!saved) {
    return recipient_not_found;
}
if (saved->conflict) {
    return message_request_conflict;
}
```

`nullopt` 表示账号检查失败，沿用接收人不存在错误 `1010`；`conflict` 返回新增的 `1015`。首次保存和内容一致的重复请求都构造同一个成功响应：

```cpp
{"error": 0, "msg": "saved", "message_id": saved->id}
```

客户端不需要知道本次是首次插入还是一致重试，因为两种情况最终对应同一条数据库消息。

广播由 `created` 决定：

```cpp
if (!saved->created) {
    return {std::move(response), std::nullopt, {}};
}
```

只有 `created=true` 才生成 `2023`。首次保存时，消息通知投递给接收方，也投递给发送方；自己给自己发消息时只投递一次。重复请求只返回 `2022` 确认，不重新广播。

这避免了重试导致双方界面再次出现同一推送，但它不是“可靠推送”。如果第一次的 `2023` 本身丢失，重复的 `2021` 不会补发它；接收方需要通过收件补读、历史记录或后续重新登录恢复。消息保存保证一条数据库记录，在线通知仍是保存成功后的一次投递动作。

## 5. Qt 增加两份内存状态和一份磁盘记录

`ChatConnection.h` 新增：

```cpp
QString pending_request_id_;
std::optional<ChatMessage> retry_message_;
```

它们与原有的 `pending_message_` 分工如下：

- `retry_message_` 是当前结果未知的逻辑消息，保存接收人、正文和发送人，是重试身份对应的内容状态。
- `pending_request_id_` 是该逻辑消息的 UUID。
- `pending_message_` 只是当前已经写到网络上、正在等待 `2022` 的发送快照。

`send_message()` 开始时仍要求已认证且没有在途消息。若已经存在 `retry_message_`，但用户输入的接收人或正文不同，客户端拒绝创建新消息，因为旧请求的结果尚未确定：

```cpp
if (retry_message_ &&
    (retry_message_->recipient_id != recipient_id ||
     retry_message_->text != text)) {
    emit message_rejected("上一条消息结果未知，请先重新登录以确认。");
    return false;
}
```

接收人和正文相同则继续调用 `send_pending_message()`，复用原 ID。没有待重试消息时，客户端创建 `ChatMessage`，通过：

```cpp
pending_request_id_ =
    QUuid::createUuid().toString(QUuid::WithoutBraces);
```

生成 36 字符 ID，再调用 `save_pending_send()`。

保存顺序是“先落盘，再发送”。如果无法写入本地文件，客户端清除刚生成的内存状态并拒绝发送，避免出现服务端已经收到请求、客户端却没有保存请求 ID 的情况。

## 6. pending-sends.ini 如何保存请求

`load_pending_send()` 从：

```cpp
QCoreApplication::applicationDirPath() + "/pending-sends.ini"
```

读取记录。文件结构按“用户 ID → 请求 ID → 接收人和正文”分组。`start()` 的执行顺序是：

```cpp
reset();
user_id_ = user_id;
load_pending_send();
token_ = token;
```

先建立当前账号身份，再加载该账号的记录，因此不同账号的记录不会混用。

`save_pending_send()` 使用 `QSettings` 写入或删除当前请求组。存在 `retry_message_` 时保存 `recipient_id` 和 `text`；不存在时调用 `settings.remove("")` 删除整个请求组。`settings.sync()` 将改动同步到文件，随后根据 `settings.status()` 判断是否成功。

`send_pending_message()` 先把 `retry_message_` 复制到 `pending_message_`，然后发送：

```cpp
{
    "recipient_id": ...,
    "text": ...,
    "request_id": pending_request_id_
}
```

现有客户端仍一次只等待一条发送响应。成功后先处理当前记录，再从文件中加载下一项；因此文件中存在多个待确认组时，也不会并发发送多条。

## 7. 认证成功后自动重试

认证响应成功后，代码先完成：

```cpp
state_ = State::Authenticated;
emit authenticated(user_id_);
```

随后检查：

```cpp
if (retry_message_) {
    send_pending_message();
}
```

进程重启后，`start()` 从磁盘恢复 `retry_message_` 和原 UUID。TCP 认证完成后，客户端用同一接收人、正文和请求 ID 再发一次 `2021`。服务端返回首次保存的原消息 ID，因此数据库不会新增记录。

短暂断线时，`reset()` 会清除 `pending_message_` 和网络连接状态，但不会删除 `retry_message_`、`pending_request_id_` 或磁盘记录。当前在途快照消失，逻辑请求仍然保留；重新认证后可以再次发送。

## 8. 成功确认如何清理状态

收到成功的 `2022` 后，客户端按以下顺序执行：

```cpp
auto message = *pending_message_;
message.id = response["message_id"];
pending_message_.reset();

retry_message_.reset();
const bool removed = save_pending_send();
pending_request_id_.clear();

emit message_saved(message);
```

此时 `retry_message_` 已经为空，因此 `save_pending_send()` 会删除当前请求组。客户端用服务端返回的消息 ID 更新内存中的消息，再发出 `message_saved`，聊天页据此加入消息气泡并写入 SQLite。

如果磁盘删除失败，`removed` 为 `false`。客户端仍将消息视为服务端已经保存，因为收到了有效 `2022` 和消息 ID；同时提示本地待确认记录清理失败。下次登录时旧记录仍存在，会再次发送同一 UUID。服务端识别为内容一致的重复请求，仍返回原消息 ID，客户端再尝试删除记录。这条路径不会新增数据库消息。

删除成功后，客户端调用 `load_pending_send()` 加载下一项。若还有其他请求，继续自动发送。

## 9. 不同失败为什么保留或删除请求

收到错误响应时，客户端首先认为本次网络请求已经结束，清除 `pending_message_`。随后根据错误码决定是否保留持久化记录。

`1009` 表示消息存储暂不可用。此时数据库写入可能没有发生，也可能已经提交但成功响应没有返回。客户端无法确定结果，所以保留 `retry_message_`、请求 ID 和文件记录，允许之后用同一 UUID 重试。

其他明确错误会删除待确认记录。例如：

- `1010`：接收人不存在，服务端明确没有保存这条消息。
- `1015`：请求 ID 已用于不同内容，继续使用当前正文无法得到成功结果。
- 未知的明确业务拒绝：本次请求已经被服务端处理为失败。

如果本地发现最终 JSON 帧超过 1024 字节，`send_frame()` 根本不会把请求写到网络，因此客户端也能确定服务端从未接收它。该路径会清除当前待确认记录并提示缩短正文。

代码没有遍历处理所有错误类型，而是用 `1009` 作为“结果未知”的保留条件。这与当前服务端错误语义绑定；以后新增可能表示提交结果未知的错误码时，需要同步修改客户端判断。

## 10. ChatPage 避免误清空新草稿

发送确认到达时，`ChatPage` 原来会无条件清空输入框。自动重试可能在用户已经切换聊天或输入另一段文字后才完成，如果仍直接清空，会破坏新草稿。

现在只有两个条件同时满足才清空：

```cpp
current_peer_ == message.recipient_id
&& composer_->toPlainText() == message.text
```

当前聊天对象必须是该消息的接收人，输入框正文也必须仍是这条消息的正文。否则只把确认消息加入会话和本地缓存，保留当前输入。

`.gitignore` 还加入 `**/pending-sends.ini`，防止包含明文正文的待确认文件被提交到仓库。

## 11. 三条完整执行路径

首次发送时，Qt 生成 UUID，先写入待确认文件，再发送 `2021`。Session 把请求交给 LogicContext，MessageStore 锁定双方账号，按发送者和 UUID 查询不到记录后插入并提交。分发器返回 `2022`，同时为首次保存生成 `2023`。Qt 收到确认后移除文件记录，并把同一个消息 ID 加入聊天和本地缓存。

确认丢失时，服务端已经提交，但 Qt 没有收到 `2022`。断线或进程退出清除当前 `pending_message_`，不会删除磁盘上的请求 ID。重新登录后，Qt 恢复原接收人和正文，用同一 UUID 发起请求。MessageStore 在锁内找到原记录，确认接收人和正文一致，返回原消息 ID，`created=false`。分发器只返回 `2022`，不再生成 `2023`。Qt 得到原 ID，删除本地待确认记录。

请求 ID 被复用时，如果接收人或正文不同，事务内比较得到 `conflict=true`，服务端返回 `1015`。数据库和通知都不修改，避免同一个请求身份悄悄指向另一条消息。

最终语义是：相同发送者、相同请求 ID、相同接收人和正文的重试，在数据库持久化层面只对应一条消息；相应用途不同则明确冲突。它没有承诺在线推送的可靠重投，也没有送达或已读确认。待确认文件仍是明文，程序目录必须可写；幂等范围只覆盖当前文件所保存的请求 ID，不是跨设备同步。
