# 阶段六单元 1：按私聊会话向前分页读取双向历史

日期：2026 年 11 月 10 日。分支：`stage/06-history-friends`。状态：MSVC 构建与核心流程验证完成，待用户验收。

本单元从已经验收的阶段五 `main` 开始，只增加服务端双向历史查询。读完应当能够解释：为什么已有收件查询不能直接恢复完整私聊，SQL 怎样限制两个方向，身份从哪里取得，以及字节截页后游标为什么不能推进到未返回的消息。

## 1. 原实现缺什么，本次架构改变在哪里

原 `2031/2032` 按 `recipient_id` 查询当前账号收到的消息，使用 `id > after_message_id` 升序补读。这适合登录后补回收件数据，却无法包含自己以前发出的消息。`messages` 表其实已经保存了双方的 `sender_id`、`recipient_id`、正文和时间，所以本次直接增加查询，不新建会话表或复制历史数据。

原调用路径为：

```text
Session strand：解帧、按连接顺序排请求、复制认证身份
  → 单个逻辑线程：MessageDispatcher 分发
      → MessageStore：已有同步连接执行 SQL
  → Session strand：把响应交给原发送队列
```

这条路径、对象所有权和线程边界保持不变。Server 仍拥有 MessageStore 和 MessageDispatcher，分发器借用存储，Session 借用分发器；新函数只在原来的单个逻辑线程执行。客户端本单元不变，Qt 的完整历史入口仍未接通。

代码按依赖先补存储接口和查询，再定义响应与保存大小检查，最后接处理函数和分发调用点。下面沿这个顺序解释全部变化。

## 2. 先增加一个有明确身份边界的存储接口

在 [MessageStore.h](../../../server/ChatServer/include/MessageStore.h) 增加：

```cpp
std::vector<StoredMessage> read_history(
    std::int64_t self_id, std::int64_t peer_id,
    std::int64_t before_message_id, std::size_t limit);
```

`self_id` 是已认证身份，`peer_id` 是要查看的对方，`before_message_id` 是排他的历史上界，`limit` 是最多查询的行数。存储层接收已校验参数，不再重复解析 JSON 或验证 Token。

返回类型继续使用已有 `StoredMessage`，其字段是 `id`、`sender_id`、`text` 和 `created_at`。无需为新查询另造一种记录：整页已经确定自己与对方，`sender_id` 等于自己时是自己发出的消息，等于对方时是来信。查询双方都是自己时，也仍是一条数据库记录。

类中新增 `select_history_` 预处理语句成员，声明在连接之后，与其他语句一样依赖 `connection_`。构造注释同步改为覆盖历史查询；数据库连接数量和存储对象的生命周期没有变化。

## 3. 构造时准备 SQL，把两个方向同时限制在自己与对方之间

[MessageStore.cpp](../../../server/ChatServer/src/MessageStore.cpp) 的构造函数保留原来的连接与 3 条语句，在初始化列表末尾增加第 4 条：

```sql
SELECT id, sender_id, body,
       DATE_FORMAT(created_at, '%Y-%m-%d %H:%i:%s.%f')
FROM messages
WHERE (
    (sender_id = ? AND recipient_id = ?)
    OR
    (sender_id = ? AND recipient_id = ?)
)
AND (? = 0 OR id < ?)
ORDER BY id DESC
LIMIT ?
```

前两组条件分别对应“自己 → 对方”和“对方 → 自己”。它们用 `OR` 合成同一个私聊范围，外层括号再让游标条件作用于两个方向。只写“发送方是自己或接收方是对方”会扩大范围，不能表达两个人的聊天。

例如认证身份为 A，对方为 B，那么 A→C、C→A、B→C 都不满足完整条件，不会进入这次结果。即使请求里额外填了 C 的 `user_id` 或 `self_id`，处理函数也不会用它们替换 Session 身份。

游标为 `0` 时，`? = 0` 成立，不限制历史上界，所以取最近的一页；其他情况下，只允许 `id < before_message_id`。使用 `0` 表示首次查询，也避免把最大 int64 当作排他上界而排除 ID 恰好等于它的记录。

`ORDER BY id DESC` 明确结果从新到旧，`LIMIT` 限制返回行数。这里定义的是查询语义；本单元没有做执行计划或性能测试，也没有据此宣称数据库一定采用某种索引扫描。表结构与既有索引保持不变。

`prepare_statement()` 在构造时完成，得到当前连接上的语句句柄；它不会当场读取某个用户的历史。之后每次查询复用这条语句，绑定不同身份与游标。

## 4. 查询时依次绑定参数，把数据库视图复制成消息值

新增的 `MessageStore::read_history()` 先创建局部 `boost::mysql::results result`，然后执行：

```cpp
connection_.native().execute(
    select_history_.bind(
        self_id, peer_id, peer_id, self_id,
        before_message_id, before_message_id,
        static_cast<std::uint64_t>(limit)),
    result);
```

7 个参数与 SQL 占位符一一对应：前 4 个决定两个方向，中间 2 个把同一个游标用于首次标志判断和排他比较，最后一个控制行数。参数作为值传给预处理语句，不拼进 SQL 文本。

`execute()` 同步返回后，`result` 持有查询结果。函数为返回 vector 预留本次行数，再按 SELECT 的列顺序读取：

```cpp
messages.push_back({
    row.at(0).as_int64(),
    row.at(1).as_int64(),
    std::string(row.at(2).as_string()),
    std::string(row.at(3).as_string()),
});
```

`row` 与 `as_string()` 是依赖 `result` 的视图，两个 `std::string` 把正文和时间复制出来。返回 vector 后，局部 `result` 可以销毁；分发器仍能使用自己的记录值序列化响应。没有记录时自然返回空 vector，不额外查询对方账号是否存在；不存在的对方与没有聊天历史都返回空页。

这一段与收件查询的转换方式一致，保留在各自函数中便于直接阅读，没有顺手重构成新的查询框架。

## 5. 再定义历史协议，使它与收件补读分开

[MessageDispatcher.h](../../../server/ChatServer/include/MessageDispatcher.h) 增加 `kReadHistoryRequest = 2041` 和 `kReadHistoryResponse = 2042`。错误继续使用 `2099` 和已有错误码，不增加第二套错误体系。

下面只是协议示例，ID 与时间用于说明字段，不是本次临时账号的运行记录：

```json
{"peer_id":10002,"before_message_id":0,"limit":2}
```

成功响应：

```json
{
  "error": 0,
  "msg": "ok",
  "peer_id": 10002,
  "messages": [
    {"message_id":42,"sender_id":10001,"text":"我发出的消息","created_at":"2026-11-10 10:00:02.000000"},
    {"message_id":38,"sender_id":10002,"text":"对方发来的消息","created_at":"2026-11-10 10:00:01.000000"}
  ],
  "next_before_message_id": 38,
  "has_more": true
}
```

响应数组严格按 ID 降序，外层 `peer_id` 标识正在查看哪段私聊。下一次把 `38` 放进 `before_message_id`，查询条件就是 `id < 38`，不会重复返回 `38`。以后 Qt 接入时需要按自己的升序消息模型合并，不能直接把数组当作从旧到新的气泡顺序追加。

[MessageDispatcher.cpp](../../../server/ChatServer/src/MessageDispatcher.cpp) 新增 `serialize_history_page()`，集中生成 `error/msg/peer_id/messages/next_before_message_id/has_more` 并 `.dump()` 成拥有数据的字符串。原来的 `message_json()` 继续生成同一组记录字段，其注释同步说明收件与历史共同使用。

两种查询的游标方向不同：

| 查询 | 消息范围 | 比较条件 | 顺序 | 继续查询 |
|---|---|---|---|---|
| `2031/2032` 收件补读 | 自己收到的所有消息 | `id > after_message_id` | 升序 | 从最近已补读处向新消息推进 |
| `2041/2042` 私聊历史 | 自己与某个对方的双方消息 | `id < before_message_id`，首次除外 | 降序 | 从本页最早记录向更早消息推进 |

新发送的消息 ID 更大，不会进入已经固定的历史上界，因此不会像按页号和 `OFFSET` 切片那样挤动继续读取的位置。重新用 `0` 查询则会看到最新记录。历史查询仍不删除消息或标记已读。

## 6. 新响应比旧响应更大，因此配套修改保存检查

历史响应多了外层 `peer_id`，游标字段名也变长。原 `handle_send_message()` 只预估收件响应大小，会出现“消息已保存且能收件补读，但装不进一条历史响应”的新问题。

因此在原有检查位置同时生成两种单条页：

```cpp
if (serialize_message_page(
        nlohmann::json::array({message_json(preview)}),
        largest_id, false).size() > protocol::kMaxBodyLength
    || serialize_history_page(
        nlohmann::json::array({message_json(preview)}),
        largest_id, largest_id, false).size() > protocol::kMaxBodyLength) {
    return {error_response(request.id, ErrorCode::response_too_large,
                           "message too large for read response"),
            std::nullopt};
}
```

`preview` 沿用原来的最大 int64 消息 ID、真实发送方、实际正文和固定宽度时间；历史预估的 `peer_id` 与游标也取最大 int64，覆盖两端查询时可能不同的对方 ID。`false` 比 `true` 多 1 个 JSON 字符，因此按更大的表示检查。

这里比较的是整个响应 JSON 的字节数，不是正文字符数，也不是 vector 的容量。任一单条页超过 1024 字节，返回 `1004`，不执行 INSERT；否则保存、`2022` 确认和 `2023` 推送都沿原路径执行。这是本单元对已有发送流程的必要配套改动，新的可发送正文上限可能比旧版本略小。

新检查只约束以后的保存，无法倒过来修复旧版本或外部写入的超长记录。历史分页遇到单条也装不下的记录会明确报错，不悄悄丢弃它。

## 7. 接入处理函数：先校验，再查询，最后按字节装页

新增的 `handle_read_history()` 接收 `request`、`self_id` 与存储引用。`self_id` 是调用者从 Session 身份副本传入的值，不从请求 JSON 读取。

第一步沿现有输入边界解析 JSON：解析异常转换为 `1001`；非对象、缺字段或类型与范围错误转换为 `1002`。约束是正 int64 `peer_id`、非负 int64 `before_message_id`，以及 1 至 20 的整数 `limit`。全部满足后才用 `get<...>()` 提取具体值。

第二步调用：

```cpp
rows = messages.read_history(
    self_id, peer_id, before_message_id, limit + 1);
```

多查的一条只用于判断是否还有更早记录，所以返回给客户端仍不能超过 `limit`。数据库异常只在这个能转换业务响应的边界捕获，返回 `1009`；不会把数据库故障解释成空历史。存储层和 Session 层不重复捕获这次错误。

第三步构造一个初始成功页：消息数组为空、游标保持请求的 `before_message_id`、`has_more=false`。如果没有记录，直接返回这份空页。循环再逐条尝试：

```cpp
page.push_back(message_json(row));
auto candidate = serialize_history_page(
    page, peer_id, row.id, page.size() < rows.size());
```

这里有 3 份不同状态：`rows` 是本次查询到的记录，`page` 是正在试装的数组，`body` 是上一份已经确认不超长、可以真正返回的完整响应。`candidate` 合法才移动给 `body`，同时把本次记录的 ID 写进响应游标。

达到条数上限时停止；字节不足时也停止。比如查得 `[42, 38, 35]`，请求上限为 2：如果能装 2 条，返回 `[42, 38]`，游标为 `38`；如果只能装第一条，返回 `[42]`，游标为 `42`。两种情况都有尚未返回的记录，所以 `has_more=true`。

当第二条使 `candidate` 超长，`page` 虽然已经试放了它，但函数返回的是上一份合法的 `body`。上一份响应已经知道查询结果中还有后续记录，其游标仍停在实际返回的那条，下一页不会越过未返回的数据。不能把 `rows.back().id` 直接作为游标，因为它可能只是额外查到或未装下的记录。

如果第一条就超长，没有任何合法单条页可返回，处理函数返回 `1004`，保持调用方原有翻页位置。最后用 `kReadHistoryResponse` 和拥有数据的 `body` 构成 `protocol::Frame`，交给原异步返回路径。

## 8. 最后登记分发，让已认证 Session 才能调用

`MessageDispatcher::dispatch()` 的认证前置判断保持原样：没有 `user_id` 的普通业务统一返回 `1005`。只有通过这一步，新增 switch 分支才执行：

```cpp
case kReadHistoryRequest:
    return {handle_read_history(request, *user_id, messages_),
            std::nullopt};
```

`*user_id` 先成为 `self_id`，再进入 SQL；客户端只控制对方和游标。结果没有身份变更或在线投递动作，因此不会重新登记在线索引，也不向对方推送“有人查了历史”。

运行时顺序为：Session 解出 `2041`，按原请求队列提交到逻辑池，分发器校验身份和字段，MessageStore 在同一逻辑线程执行 SQL 并复制记录，处理函数装成不超过 1024 字节的 `2042`；结果再投回原 Session strand，由现有发送队列编码并写入 socket。Session 的 `shared_ptr self` 和返回帧沿原路径保活，没有新增异步引用或裸指针。

配套更新了项目根 `AGENTS.md` 的阶段六分支、当前接口与验收状态；阶段五出口保持历史记录，不将本单元写成阶段五已完成内容。Qt、建表 SQL、构建目标、Token 和线程模型均未修改。

## 9. 使用与实际验证

在项目根目录使用现有 MSVC 构建目录：

```powershell
cmake --build .work/build/ChatServer-mysql-msvc --config Release --target ChatServer --parallel 4
```

服务依赖和启动方式沿用[阶段五出口记录](../../handoff/stage-05-chat-mvp-exit.md)。先通过实际登录获得 Token，再在 TCP 连接发送 `2011` 完成认证，之后按第 5 节的 `2041` JSON 查询。当前 Qt 不发送新接口，不能靠点击原历史菜单验收此单元。

本次 MSVC Release 构建成功。真实 GateServer、ChatServer、Redis 与 MySQL 联调中，A、B 的 6 条双向消息按 `2 + 2 + 2` 向前翻页，内容、发送方与时间字段正确，没有重复或遗漏；A 与 C、B 与 C 的记录没有混入。按 20 条上限读取时，因字节限制返回 2 条、817 字节，继续分页仍取全记录。空页保留游标，翻页期间的新消息不进入旧上界，原收件查询仍可使用。

另验证新保存大小检查、单条历史返回、旧超长记录的 `1004`、数据库断连的 `1009`，以及业务错误后连接仍可回显。临时账号、消息、Token 和测试服务已清理。本单元没有验证大数据查询性能，没有接入 Qt，没有实现好友权限、送达或已读状态；当前不存在的对方与没有历史都返回空页。用户验收后再接客户端。
