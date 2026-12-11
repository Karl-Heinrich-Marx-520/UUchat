# 阶段五单元 9：按已认证身份读取收到的消息

日期：2026 年 11 月 9 日。状态：MSVC 构建与真实服务核心流程验证完成，待用户验收。

本单元让接收方能取回单元 8 已保存的消息：A 在 B 离线时提交文本，B 上线并认证后，按消息 ID 顺序读取发给自己的记录。读取只查询数据库，不删除消息，也不记录“已送达”；同一游标可以重复读取。

## 1. 设计目的与架构变化

单元 8 的 `2021/2022` 已经解决“把消息保存到哪里”，但 `MessageStore` 只有保存接口，接收方没有读取入口。本次增加一个查询业务：`MessageDispatcher` 识别读取请求，`MessageStore` 从同一条 MySQL 连接查询，再通过既有 Session 发送队列返回。

```text
启动：Server 拥有 TokenStore、MessageStore、MessageDispatcher
                              ▲                 │
                              └──── 借用存储 ───┘
                                                ▲
                                      Session 借用分发器

运行：B 的 TCP 连接
        → B 的 Session strand：切帧、请求排队、复制 user_id_
        → 单个逻辑线程：MessageDispatcher::dispatch()
                         → handle_read_messages()
                         → MessageStore::read_messages()
                         → MySQL messages 表
                         → 复制字段、生成有界 JSON 页面
        → B 的 Session strand：响应排队、异步发送
```

对象所有权和线程边界沿用上一单元。没有新增服务、数据库连接或线程；`Server` 与 `Session` 本次无需修改。Session 仍调用 `dispatcher.dispatch(request, user_id)`，分发器仍借用 `MessageStore`，数据库操作仍由单个逻辑线程串行执行。

本单元的核心取舍是先实现接收方主动读取。稳定用户 ID 用来查询长期消息，Session UUID 仍只标识当前连接。读取无需通过 `online_sessions_` 查找接收方，因为请求本身就来自接收方的已认证连接；在线主动推送再使用在线索引。

## 2. 先确定读取契约

[MessageDispatcher.h](../../../server/ChatServer/include/MessageDispatcher.h) 增加两个消息 ID：

| 消息 ID | 用途 |
|---|---|
| `2031` | 请求读取当前用户收到的消息 |
| `2032` | 返回消息页面与下一次读取的游标 |
| `2099` | 复用既有业务错误响应 |

认证后发送 `2031`，正文示例：

```json
{"after_message_id":0,"limit":2}
```

`after_message_id` 必填，范围是 `0` 至 int64 最大值，表示“只读取 ID 大于这个值的消息”；第一次从 `0` 开始。`limit` 必填，范围是 `1` 至 `20`，表示本页最多返回多少条。分页同时受现有 1024 字节帧体限制，因此实际条数可能小于 `limit`。

成功的 `2032` 正文示例：

```json
{
  "error": 0,
  "msg": "ok",
  "messages": [
    {
      "message_id": 21,
      "sender_id": 10010,
      "text": "你好",
      "created_at": "2026-11-09 10:00:00.123456"
    }
  ],
  "next_message_id": 21,
  "has_more": true
}
```

`next_message_id` 是本页最后一条实际返回的消息 ID。下一次把它填入 `after_message_id`，就能继续读取；空页保持原游标。`has_more` 表示本次查询时还有未放入当前页的消息，不承诺未来不会收到新消息。

请求不需要指定接收方。即使 JSON 额外带上 `recipient_id` 或 `user_id`，读取处理函数也不会用它们选择账号；真正的接收方是 Session 已认证的用户 ID。消息正文按原字符串返回，时间使用 MySQL 当前连接时区下的 `YYYY-MM-DD HH:MM:SS.ffffff` 表示，没有附加 UTC 时区标记。

## 3. 服务启动：准备第三条 SQL

先看 [MessageStore.h](../../../server/ChatServer/include/MessageStore.h)。新增的查询结果类型是：

```cpp
struct StoredMessage {
    std::int64_t id;
    std::int64_t sender_id;
    std::string text;
    std::string created_at;
};
```

这是从数据库结果到响应 JSON 之间的数据。`id`、`sender_id` 按值保存，两个字符串拥有自己的内容；后面局部 `boost::mysql::results` 销毁后，返回的数据仍然有效。它不是新的连接对象，也不持有数据库字段视图。

类增加 `read_messages(recipient_id, after_message_id, limit)` 方法与 `select_messages_` 成员。[MessageStore.cpp](../../../server/ChatServer/src/MessageStore.cpp) 的构造函数在原有两条语句之后准备查询：

```sql
SELECT id, sender_id, body,
       DATE_FORMAT(created_at, '%Y-%m-%d %H:%i:%s.%f')
FROM messages
WHERE recipient_id = ? AND id > ?
ORDER BY id ASC
LIMIT ?
```

三个占位符依次对应接收方、排他的读取起点、最多查询行数。预处理语句属于现有连接，启动时准备一次，之后重复绑定参数；查询没有拼接客户端输入。`DATE_FORMAT()` 将时间转成固定宽度字符串，后续可以和正文一样复制出来。

现有 `(recipient_id, id)` 索引与查询条件匹配，因此本次无需修改表结构。`ORDER BY id ASC` 确定读取顺序；使用 `id > 游标`，不要求消息 ID 连续，也不会把其他接收方占用的 ID 当成自己的消息。

## 4. 请求入口：Session 如何把身份交给业务

客户端必须先完成已有的 `2011/2012` 认证。Session 在自己的 strand 内把认证结果写入 `user_id_`，并在在线登记完成后继续处理请求队列。

收到 `2031` 后，未修改的 `Session::dispatch_next()` 仍按以下顺序执行：

1. 在 Session strand 取出队首帧，设置 `processing_ = true`，复制当前 `user_id_`。
2. 第一次 `post` 把帧、身份副本和分发器引用交给逻辑池；任务中的 `self` 保活 Session，work guard 保活返回响应所需的 I/O 执行器。
3. 逻辑线程实际调用 `dispatcher.dispatch(request, user_id)`。

因此逻辑业务使用的是提交任务时确定的身份副本，不会跨线程读取 Session 的成员。

[MessageDispatcher.cpp](../../../server/ChatServer/src/MessageDispatcher.cpp) 的 `dispatch()` 保留原有认证顺序。未认证时先返回 `1005`；认证成功后，新增的 switch 分支执行：

```cpp
case kReadMessagesRequest:
    return {handle_read_messages(request, *user_id, messages_), std::nullopt};
```

这里 `*user_id` 直接成为 `handle_read_messages()` 的 `recipient_id`。`messages_` 来自构造时注入的存储引用；返回的 `authenticated_user_id` 为空，因为查询不会改变连接身份。

## 5. 逻辑线程：校验参数，再执行查询

`handle_read_messages()` 先解析 JSON，解析失败返回 `1001`；随后检查对象、游标和数量是否符合第 2 节契约，失败返回 `1002`。检查通过才读取数值并访问数据库。

关键查询调用是：

```cpp
rows = messages.read_messages(recipient_id, after_message_id, limit + 1);
```

为什么多查一条？假设客户端最多要 2 条，数据库只查 2 条且恰好返回 2 条，就无法判断是否还有第 3 条。查询 3 条后，前 2 条用于本页，第 3 条只提供“还有后续”的证据。业务请求最多 20 条，因此单次最多查询 21 条，不会把整个收件箱读进内存。

`MessageStore::read_messages()` 按以下语句绑定并执行：

```cpp
boost::mysql::results result;
connection_.native().execute(
    select_messages_.bind(recipient_id, after_message_id,
                          static_cast<std::uint64_t>(limit)), result);
```

这里存储层的 `limit` 已经是业务层传下来的 `请求数量 + 1`。SQL 同步执行时，占用的是逻辑线程；两个 I/O worker 仍可处理网络回调，但其他逻辑请求要等待本次查询完成。

执行成功后，函数按 SELECT 的列顺序读取：

```cpp
for (const auto row : result.rows()) {
    messages.push_back({
        row.at(0).as_int64(), row.at(1).as_int64(),
        std::string(row.at(2).as_string()),
        std::string(row.at(3).as_string()),
    });
}
```

`row` 和 `as_string()` 提供的是依赖 `result` 的视图。两个 `std::string(...)` 把数据复制进 `StoredMessage`，返回的 `vector` 因而独立于局部查询结果。没有行时，循环不执行，正常返回空 vector。

数据库失败则抛出系统错误，由业务函数的数据库调用边界转换为 `1009`。查询失败与“没有消息”是不同结果，不能在 catch 中返回空页。

## 6. 组装页面：数量和字节长度同时受限

查询返回后还不能直接把所有行塞进一个帧：20 条小消息和 20 条大消息的 JSON 长度不同，中文、引号与控制字符的编码长度也不同。

本次新增两个局部辅助函数：`message_json()` 统一一条消息的响应字段；`serialize_message_page()` 生成完整页面 JSON 字符串。它们也供保存前的单条可读性检查使用，避免两处使用不同的响应结构。

读取处理先建立空 JSON 数组，并生成一份空页字符串：

```cpp
auto page = nlohmann::json::array();
auto body = serialize_message_page(page, after_message_id, false);
```

此时 `body` 已经是可返回的成功响应：消息数组为空，游标保持请求值，`has_more=false`。如果查询没有结果，直接返回它。

有结果时，循环逐条尝试装入：

```cpp
page.push_back(message_json(row));
auto candidate = serialize_message_page(
    page, row.id, page.size() < rows.size());
```

`candidate` 是本次尝试的完整响应，`body` 则保存上一次成功装入后的完整响应。只有 `candidate.size() <= 1024`，才执行 `body = std::move(candidate)`。这里检查的是实际 UTF-8 JSON 字节数，包含数组、字段名、转义和游标。

循环有两个停止条件：

- 已装满请求的 `limit` 条：额外查到的记录只用于判断 `has_more`。
- 下一条让完整响应超过 1024 字节：返回此前保存的 `body`，让这一条留在下一页。

第二种情况下，上一份 `body` 已经知道查询结果中还有当前这一条，所以其中的 `has_more` 为 `true`。游标也仍是上一条成功装入的消息 ID，不会推进到未返回的记录。

例如本次查询得到 `[21, 25, 30]`，请求上限是 2：若前 2 条能装下，就返回 `[21, 25]`、游标 `25`、`has_more=true`；若只有第 1 条能装下，就返回 `[21]`、游标 `21`、`has_more=true`。下次查询分别从 `id > 25` 或 `id > 21` 开始。

若第 1 条本身就装不下，返回 `1004`，不返回成功游标，不截断正文，也不自动跳过该记录。这针对旧版本或外部写入的超长数据；重试相同游标仍会遇到它，需要后续调整协议或处理这条记录。

## 7. 为什么保存路径也要调整

原发送请求只包含接收方与正文。读取响应还包含消息 ID、发送方、时间和分页字段，因此“发送帧没超过 1024 字节”不能证明“读取时也能放下”。

`handle_send_message()` 在 JSON 校验之后、调用 `save_message()` 之前增加检查：

```cpp
const auto largest_id = std::numeric_limits<std::int64_t>::max();
const storage::StoredMessage preview{
    largest_id, sender_id, text, "0000-00-00 00:00:00.000000",
};
```

数据库此时尚未分配消息 ID，所以用 int64 最大值占据 ID 可能需要的最大十进制宽度；发送方 ID 已由认证确定，时间使用与查询格式相同的 26 字符占位字符串。这个 preview 只用于计算长度，不会写进数据库。

随后用同一组 JSON 辅助函数构造“只含该消息的一页”，游标也使用最大 ID。检查选择 `has_more=false`，它的 JSON 文本比 `true` 多 1 字节。若完整页超过上限，发送请求返回 `1004`，不执行 INSERT；否则继续原保存流程。

这使本版本通过正常发送入口新保存的消息，都能单独作为一页读出。限制按实际编码后的完整响应计算，不是固定的“最多多少个汉字”。本轮边界验证中，5 位发送方 ID 对应的纯 ASCII 正文可接受 829 字节；这只是该字段组合下的实测值，不是对所有正文类型统一规定的字符数。

原有消息 ID、`2022` 成功响应与其他存储错误不变。本次新增的行为是：原本仅满足发送帧长度、但读取页放不下的正文，会在保存前被拒绝。

## 8. 返回 Session：读取不会改变连接或数据库状态

业务最终返回：

```cpp
return {kReadMessagesResponse, std::move(body)};
```

外层 `dispatch()` 把它包装成 `DispatchResult`。现有逻辑任务第二次 `post` 将结果、`self` 和 work guard 移回原 Session strand。Session 检查连接是否已经停止；仍有效时，把帧加入发送队列，再继续处理下一条请求。

因此查询函数返回不等于 socket 已经写完，socket 写完也不等于客户端已保存消息。本单元没有修改 `messages` 表中的行，没有删除记录，没有服务端读取游标或已送达标记。客户端下一次提交什么游标，决定它从哪里继续查询；相同游标可以重复得到相同记录。

## 9. 实际验证与当前边界

本机复用已有 MSVC x64 Release 构建目录，ChatServer 增量构建成功。真实注册登录后，发送方在接收方未建立 TCP 连接时保存文本；接收方认证后能读回中文、换行、引号与发送方 ID，时间字段符合约定格式。

实际验证了按条数的“2 条、1 条、空页”读取与游标续读、重复读取不删除记录，以及额外指定其他接收方 ID 不改变查询身份。按字节分页时，读取上限设为 20，两条各含 500 字节正文的消息被分为两页，帧体分别为 658、659 字节。单条读取页边界以内的正文能保存并读回，超过边界 1 字节返回 `1004` 且未入库。未认证、非法游标或数量、旧超长记录和数据库连接失效，分别返回预期的 `1005/1002/1004/1009`。临时账号和消息已清理，测试服务正常退出。

本轮没有重复运行未修改的协议测试，也没有修改或联调 Qt 窗口。现有 Qt 客户端尚未主动发送 `2031`，需后续接入。在线推送、送达确认、客户端持久化游标与聊天界面属于后续单元；当前仍使用单条同步数据库连接，没有连接池或自动重连。服务运行与已有 messages 表的准备方式继续参见单元 8。
