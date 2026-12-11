# 单元 13：从双方消息恢复最近会话列表

日期：2026 年 11 月 15 日。分支：`stage/06-history-friends`。本单元完成服务端 `2111/2112`，通过已经保存的消息查询最近聊过的人、对方用户名及最后一条消息，解决“只有自己发过消息的会话无法被收件补读发现”的数据入口缺口。MSVC 构建和真实服务核心流程已验证，等待用户验收。

Qt 的登录恢复留在下一单元接入。用户特别要求注意界面审美，后续沿用浅色三栏和 QQ 风格，统一处理会话项的头像、名称、摘要、时间、选中态与空态；本单元先提供这些展示所需的真实数据。

## 1. 从当前行为确定查询的职责

当前 `ChatPage::begin_session()` 登录时清空内存会话列表，然后 `2031/2032` 补读当前用户收到的消息。假设 A 给 B 发了一条消息，B 没有回复：数据库里有这条消息，但 A 的收件查询不会返回它，因此重新登录后的 A 无法自动发现这段会话。`2041/2042` 虽然能读取双方历史，也要求客户端先知道对方 ID，不能代替“我最近跟谁聊过”的列表。

本单元从 `messages` 中同时读取自己发送和收到的记录，按对方 ID 汇总，每个对方返回最新的一条。这里的“会话”是一项私聊摘要，与持有 socket 的 `Session` 不同，也不等同于好友。没有消息的好友不会凭空出现在结果中，已经聊过的非好友仍按原有私聊规则返回。

架构保持现有所有权和线程边界：

```text
Session strand：解帧 → 请求队列 → 复制认证身份
  → LogicRouter 选择 Context
  → Context strand：Dispatcher → 本组 MessageStore → 本组 MySQL 连接
  → Session strand：响应入发送队列
```

本次没有新增 Context、连接、线程或数据库表；只扩展已有消息存储的查询能力。独立会话状态表将来可以承载置顶、隐藏、已读位置等用户状态，本单元尚无这些写入需求。

## 2. 先增加返回数据和存储接口

修改从 `server/ChatServer/include/MessageStore.h` 开始。已有 `StoredMessage` 包含消息 ID、发送方 ID、正文和数据库时间，足以表示最后消息，因此新增结构直接组合它：

```cpp
struct StoredConversation {
    std::int64_t peer_id;
    std::string username;
    StoredMessage last_message;
};
```

`peer_id` 表示当前查看人的对方。若 A 查询 A→B，结果是 B；若 B 查询同一条消息，结果是 A。`username` 是查询时 `users` 表中的当前用户名，便于下一单元展示；本地备注仍由客户端决定显示优先级。`last_message` 保留完整正文，客户端可以用它画摘要，也可以按消息 ID 与后续历史、补读或推送合并。

这些字段都拥有数据，不会借用 SQL 结果的字符串视图。结构没有 Session UUID、Token 或密码字段，也没有把“最后消息”当成送达或已读状态。

随后增加：

```cpp
std::vector<StoredConversation> read_conversations(
    std::int64_t self_id, std::int64_t before_message_id, std::size_t limit);
```

`self_id` 必须来自认证身份；`before_message_id=0` 表示从最新会话开始，否则只返回最后消息 ID 严格小于这个值的会话。`limit` 是最多取出的会话项数。存储层接收已校验参数，返回普通 vector；空 vector 表示没有结果，数据库异常继续交给业务层转换。

最后新增成员 `select_conversations_`，由每个 MessageStore 拥有自己的预处理语句。MessageStore 已经归属某个 Context，因此新语句自然使用本组连接和 strand，不需要修改 Context 的构造、Dispatcher 的构造或 Session 参数。

## 3. 再准备 SQL：先确定对方，再找每组最后消息

`server/ChatServer/src/MessageStore.cpp` 在已有构造初始化列表末尾准备新语句，并将原来写死“四条语句”的注释改成按 Context 准备和复用。SQL 完整结构如下：

```sql
SELECT latest.peer_id, u.username, m.id, m.sender_id, m.body,
       DATE_FORMAT(m.created_at, '%Y-%m-%d %H:%i:%s.%f')
FROM (
    SELECT CASE WHEN sender_id = ? THEN recipient_id ELSE sender_id END AS peer_id,
           MAX(id) AS last_message_id
    FROM messages
    WHERE sender_id = ? OR recipient_id = ?
    GROUP BY peer_id
) AS latest
JOIN messages AS m ON m.id = latest.last_message_id
JOIN users AS u ON u.id = latest.peer_id
WHERE (? = 0 OR latest.last_message_id < ?)
ORDER BY latest.last_message_id DESC
LIMIT ?
```

先看内层 `WHERE`：它只保留自己参与的消息，两个占位符都绑定 `self_id`，不能查到另外两个人之间的消息。再看 `CASE`：自己是发送方时取接收方，否则取发送方，把 A→B 和 B→A 归到同一个 `peer_id`。在这个集合里 `GROUP BY peer_id`，`MAX(id)` 得到各对方最新消息的 ID。

这里不能直接在分组结果里随意读取 `body` 或 `sender_id`，因为这些字段必须对应刚选出的那条最新消息。因此外层通过 `m.id = latest.last_message_id` 再关联消息表，取得真实的发送方、正文和时间；关联 `users` 则得到对方当前用户名。`DATE_FORMAT` 沿用既有查询的固定格式，返回带 6 位小数秒的字符串。

分页条件放在汇总结果上，而不是放进内层消息过滤。假设数据为：

| 消息 ID | 消息方向 | 当前用户 A 看到的会话 |
|---|---|---|
| 30 | B → A | B |
| 22 | A → C | C |
| 10 | A → B | B |

汇总后应当只有 B 的 `30` 和 C 的 `22`。第一次取到 B 后，下一页游标是 `30`，应返回 C；再从 `22` 向前翻页应当为空。如果先过滤原始消息 `id < 22`，再分组，就会把 B 的旧消息 `10` 重新当作最新消息，重复返回 B。当前 SQL 先对完整的本人消息集合求 `MAX(id)`，再筛选 `latest.last_message_id`，避免这个错误。

排序使用消息 ID，与分页游标保持同一依据。项目已有的事务协调使同一用户参与的写入在分配 ID 和提交时保持顺序；本查询沿用这项保证，不以时间字符串作为排序键。现有消息表已有发送方、接收方索引，本单元未增加迁移，也没有通过压测证明这条汇总查询适合任意大的消息规模。

## 4. 执行 SQL，再复制成自有结果

构造阶段只准备语句，实际查询发生在新增的 `MessageStore::read_conversations()`：

```cpp
boost::mysql::results result;
connection_.native().execute(
    select_conversations_.bind(self_id, self_id, self_id,
                               before_message_id, before_message_id,
                               static_cast<std::uint64_t>(limit)), result);
```

前 3 个绑定值依次用于 `CASE`、发送方过滤和接收方过滤；第 4、5 个值用于首次查询判断和严格向前翻页；最后的 `limit` 按项目已有方式转成无符号参数。只有 SQL 绑定值来自本次调用，预处理语句和连接都由所属 Context 长期持有。

`execute()` 在逻辑 worker 上同步等待。返回后函数创建 `std::vector<StoredConversation>`，先按结果行数预留空间，再逐行按 `SELECT` 列顺序组装：`row[0]` 是对方 ID，`row[1]` 是用户名，`row[2]` 至 `row[5]` 组成最后消息。两个字符串内容通过 `std::string(...)` 复制，因此局部 `result` 销毁后，返回 vector 仍可被 Dispatcher 安全序列化。

函数不重复捕获数据库异常，也不在存储层解析 JSON 或验证 Token。它的边界是“在本组 strand 中，用认证身份查询并返回自有数据”。

## 5. 为新结果定义协议和统一序列化

存储就绪后，`server/ChatServer/include/MessageDispatcher.h` 增加 `kReadConversationsRequest=2111` 和 `kReadConversationsResponse=2112`，ILV 编码与正文上限继续使用既有协议。

请求正文：

```json
{"before_message_id":0,"limit":20}
```

成功响应示意：

```json
{
  "error":0,
  "msg":"ok",
  "conversations":[
    {
      "peer_id":10002,
      "username":"bob",
      "last_message":{
        "message_id":30,
        "sender_id":10002,
        "text":"晚上见",
        "created_at":"2026-11-15 20:00:00.123456"
      }
    }
  ],
  "next_before_message_id":30,
  "has_more":false
}
```

没有会话时 `conversations=[]`，`next_before_message_id` 保留请求游标，`has_more=false`。每项外层的 `peer_id` 与当前认证用户共同确定私聊双方，内层无需重复返回接收方。

对应的 `MessageDispatcher.cpp` 先增加两个辅助函数。`conversation_json()` 把对方公开资料和 `last_message` 组成一项，其中最后消息继续调用已有 `message_json()`，保持消息 ID、发送方、正文和时间字段一致。`serialize_conversation_page()` 再把数组、下一游标和 `has_more` 组成完整响应并 `dump()`。

统一序列化有两个调用者：读取时用它生成实际回包，保存前用同一表示预估单条页长度。这样大小判断与最终编码使用相同字段，不依赖手算 JSON 开销。

## 6. 完整最后消息增加了帧开销，所以先调整发送检查

原 `handle_send_message()` 在保存前检查新消息能否装入收件单条页和历史单条页。会话项还包含对方 ID、用户名和 `last_message` 这一层，因此只通过原检查的正文可能仍装不进 `2112`。

本次在原 `StoredMessage preview` 后增加：

```cpp
const storage::StoredConversation conversation_preview{
    largest_id, std::string(32, 'x'), preview
};
```

`largest_id` 为最大 int64，预留未来消息 ID、对方 ID 和游标位数；时间使用原来的固定宽度。注册用户名最多 32 个 ASCII 字母、数字或下划线，用 32 个 `x` 预留最大用户名编码长度。随后在原来的大小判断中追加第三种序列化：把这个会话项放入单元素数组，生成完整会话页并检查是否超过 `protocol::kMaxBodyLength`。

若任意一种单条页超过 1024 字节，仍返回原有 `2099/error=1004`，不进入 `save_message()`，也不产生在线通知。通过检查后，消息事务保存、确认和实时投递顺序保持不变。

这项调整会让部分原本处于长度边缘的正文被更早拒绝，是保持“保存成功后可由所有现有读取接口取回”的代价。旧版或外部直接写入的记录不受新检查约束，所以读取路径仍需处理单项过大的情况；本单元不改写、删除或截断旧正文。

## 7. 增加读取处理函数，并接入现有认证分发

在 `MessageDispatcher.cpp` 新增 `handle_read_conversations()`。第一步解析正文，在 JSON 边界把解析错误转换成 `1001`；再检查游标是非负 int64，`limit` 是 `1` 至 `20` 的整数，不符合时返回 `1002`。客户端额外传入 `user_id` 不参与任何查询。

第二步调用 `messages.read_conversations(self_id, before_message_id, limit + 1)`。多取一项用来判断后续，但返回给客户端的条数仍受请求 `limit` 限制。这里只有数据库调用的业务转换边界捕获 `boost::system::system_error`，沿用 `message_storage_unavailable=1009`；数据库失败不会冒充没有会话，也不会让这个业务错误主动关闭 Session。

第三步逐项试装响应。先构造空页，游标保持请求值；随后把一项放入临时 `page`，用它的 `last_message.id` 生成候选完整响应：

```cpp
auto candidate = serialize_conversation_page(
    page, row.last_message.id, page.size() < rows.size());
```

候选不超长，才将它移动到 `body`；`body` 因而始终保存最后一个完整可发送页面。条数达到请求上限时停止；若下一项导致字节超限，也停止并返回之前的 `body`，游标没有越过未返回的项。上一份成功候选已经知道后面还有记录，因此 `has_more` 仍为 `true`。

如果第一项就超长，没有任何有效页面可以返回，则明确报 `1004`，不跳过该会话推进游标。下一单元 Qt 应保留当前数据并展示读取错误，不能把错误当作空列表覆盖界面。空页正常返回并保留原游标，客户端以 `has_more` 判断结束，不能仅靠条数猜测。

最后才在 `MessageDispatcher::dispatch()` 的 switch 增加：

```cpp
case kReadConversationsRequest:
    return {handle_read_conversations(request, *user_id, messages_), std::nullopt};
```

这个位置在原有认证检查之后，未认证时仍返回 `1005`。`*user_id` 来自 Session 本次请求的身份副本；分发器已经持有本组 `messages_` 引用，因此没有新增构造参数或共享服务。`std::nullopt` 表示没有认证身份变更，投递列表保持为空，查询不会通知其他用户或改动在线索引。

整个调用返回一份自有 Frame 后，原 Session 流程把它投回 Session strand，入发送队列，再推进连接的下一条业务请求。Session、Server、LogicRouter、Context 与 CMake 都无需修改。

## 8. 完整流程和分页边界

```text
客户端发送 2111，仅提供游标和条数
  → Session 解帧、排队，复制已认证身份
  → Router 选择 Context，投到该 Context strand
  → Dispatcher 检查身份与分页输入
  → MessageStore 执行 SQL：
      本人双方消息 → 确定对方 → 分组 MAX(id)
      → 关联最后消息和用户名 → 套游标 → 倒序取行
  → 复制 StoredConversation 数组
  → Dispatcher 按条数与帧体字节生成 2112
  → Session strand → 发送队列 → 客户端
```

查询从数据库重建摘要，所以 ChatServer 重启不影响结果；尚未发生消息的好友和仅在本地手动打开的空会话没有数据库记录，不会被这个接口恢复。读取不会删除消息、生成未读数、保存置顶或修改送达状态。

每一页是一次独立查询，跨页不是固定快照。如果未读取的某段会话在翻页期间收到新消息，它的最后消息 ID 会变大、移动到当前游标之前，本轮后续页可能不会再包含它。客户端应按对方 ID 合并实时变化和查询结果，需要重新查询最新列表时从 `0` 开始；接口目前不提供快照令牌，也不把这个动态列表说成任意并发情况下的一致性快照。

## 9. 使用、验证与下一步

本单元不需要数据库迁移，重新构建并启动 MSVC ChatServer 即可使用 `2111/2112`，依赖与启动方式沿用现有 MySQL、Redis、GateServer 和应用密码环境变量配置。Qt 当前尚未发送新请求，重新登录后的完整最近会话恢复将在下一单元接入，不能把服务端接口完成当作客户端已经完成。

2026 年 11 月 15 日 MSVC Release 构建及真实服务联调通过：离线对方与只发出消息可查询，双向往来只返回一项，倒序条数/字节分页、账号隔离、空页和输入错误正常；新增保存大小边界、旧超长记录错误及原收件/历史核心读取正常。ChatServer 重启后响应保持，实际数据库连接失效返回 `1009` 且 Session 仍可回显。临时账号、消息、Token 和测试服务已清理。

下一步待用户验收后，再接通 Qt 的登录查询、列表合并及视觉呈现；不会在本单元自动扩展界面实现。
