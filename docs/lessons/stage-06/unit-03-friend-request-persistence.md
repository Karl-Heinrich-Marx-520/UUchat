# 阶段六单元 3：提交好友申请并保存到 MySQL

日期：2026 年 11 月 10 日。分支：`stage/06-history-friends`。状态：MSVC 构建与真实服务端核心流程验证通过，待用户验收。

本单元完成“已认证用户提交好友申请 → 保存或复用数据库记录 → 返回申请 ID 与状态”。学习重点是申请与好友关系的区别、共享连接的所有权、数据库约束，以及一次业务请求如何穿过已有异步边界。

## 1. 当前缺口与本次边界

上一单元已经完成 Qt 双向历史。联系人页也有好友申请表单，但 `MainWindow` 仍只提示“服务端尚未接入，申请未发送”；MySQL 原有 `users` 和 `messages` 表，尚无申请记录。聊天系统当前允许按真实用户 ID 发消息，并不以好友关系作为发送前提。

本次先增加服务端申请提交。A 向 B 提交后，数据库产生一条 `pending` 记录，表示“等待 B 处理”。B 离线不影响保存；B 在线也不会在本单元收到新通知，因为申请列表与推送尚未接入。申请成功不会直接增加好友，也不改变现有聊天权限。

需要先处理一个结构问题：原 `MessageStore` 自己拥有 ChatServer 唯一的 MySQL 连接，新增好友存储无法直接复用。下面先解释这处前置调整，再讲申请表、存储和调用点，最后沿运行顺序串起新请求。

## 2. 先让消息存储借用连接，为好友存储共享同一连接做准备

原结构是：

```text
Server
  ├─ TokenStore
  ├─ MessageStore
  │    └─ MySqlConnection
  └─ MessageDispatcher：借用 TokenStore、MessageStore
```

连接藏在消息存储内部，适合原来只有一个 MySQL 业务对象的状态。现在将连接提升到共同拥有者 `Server`，两个存储各自持有业务 SQL，共用同一连接：

```text
Server
  ├─ TokenStore
  ├─ MySqlConnection database_
  ├─ MessageStore messages_ ──借用──→ database_
  ├─ FriendStore friends_   ──借用──→ database_
  └─ MessageDispatcher     ──借用──→ tokens_、messages_、friends_
```

在 [MessageStore.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/MessageStore.h) 中，构造参数从配置改为连接引用，成员也从对象改为引用：

```cpp
explicit MessageStore(uuchat::storage::MySqlConnection& connection);
uuchat::storage::MySqlConnection& connection_;
```

[MessageStore.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/MessageStore.cpp) 初始化列表由 `connection_(config)` 改为 `connection_(connection)`。此前前一句会创建连接，现在后一句只绑定已有对象。4 条预处理语句仍通过 `connection_.native().prepare_statement()` 准备，消息保存与查询中的 `execute()` 和 SQL 都保持原有行为。

引用不转移所有权，因此必须由 `Server` 保证连接活得更久。这处改变也没有使连接自动具备并发能力；运行时仍只有一个逻辑线程执行所有数据库调用。构造时连接与语句准备发生在主线程，此时 I/O worker 尚未启动。

## 3. 申请表先定义业务事实和唯一性

新增 [003_friend_requests.sql](D:/cppsoft/codex/ChatGPT/UUchat/server/common/mysql/schema/003_friend_requests.sql)，由管理员执行建表，应用运行时只读写数据。

| 字段 | 含义 |
|---|---|
| `id` | 数据库自动分配的申请 ID |
| `requester_id` | 发起申请的用户 |
| `recipient_id` | 等待处理申请的用户 |
| `greeting` | 验证消息，可为空字符串 |
| `status` | 当前申请状态，插入时默认 `pending` |
| `created_at` | 数据库生成的创建时间 |

双方 ID 都通过外键指向 `users.id`，使用稳定用户身份，不保存 Session UUID；连接关闭不影响申请存在。`CHECK (requester_id <> recipient_id)` 约束不能申请自己，业务层也会先返回明确的输入错误。

最关键的是：

```sql
UNIQUE KEY uq_friend_requests_pair (requester_id, recipient_id)
```

它表达“每个有向用户对保留一条当前申请”。A→B 重复提交复用同一条记录，B→A 则是另一条申请；双方互相申请也不会在本单元自动成为好友。该表不是每次点击的审计流水。

状态约束允许 `pending`、`accepted`、`rejected`，但当前代码只插入 `pending`，没有同意或拒绝接口，也没有重新申请策略。已有记录不会被提交操作重新改回待处理状态。`(recipient_id, id)` 普通索引为后续按接收人读取申请提供入口；本单元没有实现对应列表查询。

`greeting` 的列类型为 `VARCHAR(256)`，而协议限制的是解码后的 UTF-8 **字节数**最多 `256`，不是 256 个汉字。C++ 的 `std::string::size()` 按字节计数，这个输入上限比数据库的字符数量上限更严格。

## 4. FriendStore 保存语句，返回独立的结果值

新增 [FriendStore.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/FriendStore.h) 定义：

```cpp
struct FriendRequestResult {
    std::int64_t id;
    std::string status;
};

std::optional<FriendRequestResult> submit_request(
    std::int64_t requester_id, std::int64_t recipient_id,
    std::string_view greeting);
```

调用方负责提供认证申请人、不同的正整数对方和已限长的消息。空 `optional` 专门表示目标账号不存在；SQL 失败通过原有 Boost 异常传出，不能和用户不存在混在一起。成功结果拥有 ID 与状态字符串，离开函数后不依赖局部数据库结果。

[FriendStore.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/FriendStore.cpp) 的构造函数先绑定连接引用，再准备 3 条语句：

```sql
SELECT id FROM users WHERE id = ?

SELECT id, status FROM friend_requests
WHERE requester_id = ? AND recipient_id = ?

INSERT INTO friend_requests (requester_id, recipient_id, greeting)
VALUES (?, ?, ?)
```

这里的准备操作只让数据库解析语句并返回句柄，不会在启动时替某个用户提交申请。每次调用再通过 `bind()` 传具体值，正文作为参数绑定，不拼进 SQL。

`submit_request()` 的真实执行顺序如下。

首先取得 `database = connection_.native()`，创建局部 `boost::mysql::results result`，绑定 `recipient_id` 查 `users`。没有结果直接返回 `std::nullopt`；有结果说明对方账号存在，与是否有在线 Session 无关。

随后按申请双方查询现有记录：

```cpp
database.execute(find_request_.bind(requester_id, recipient_id), result);
if (!result.rows().empty()) {
    const auto row = result.rows().front();
    return FriendRequestResult{
        row.at(0).as_int64(), std::string(row.at(1).as_string())};
}
```

`row` 的字段依赖 `result`，所以将状态视图复制成 `std::string`。找到记录就直接返回，不执行 INSERT，不改验证消息、状态或时间。这样网络重试不会覆盖原申请内容。

最后，仅在没有现有记录时插入：

```cpp
database.execute(
    insert_request_.bind(requester_id, recipient_id, std::string(greeting)), result);
return FriendRequestResult{
    static_cast<std::int64_t>(result.last_insert_id()), "pending"};
```

`execute()` 同步等待本条 INSERT 完成，沿用连接的自动提交行为；成功后从本次结果取得数据库自增 ID。表默认填入状态和时间，代码无需生成申请 ID，也无需自己写时间。

当前只有一处写入操作，没有“同时建立两条好友关系”等多步写入，因此本单元不新增事务。这里的“查再插”依赖单个 ChatServer 的唯一逻辑线程：处理一个请求时，不会有另一个逻辑任务插入中间。数据库唯一键独立保证不能存两条同方向记录；它不会自动把多进程同时插入的冲突变成成功复用。以后支持多个 ChatServer 写同表时，需要重新处理这个竞争窗口。

## 5. 将连接和两个存储接入 Server，再把服务交给分发器

有了存储类型后，[Server.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/Server.h) 引入 `FriendStore.h`，并按下面顺序声明成员：

```cpp
uuchat::storage::MySqlConnection database_;
storage::MessageStore messages_;
storage::FriendStore friends_;
business::MessageDispatcher dispatcher_;
```

[Server.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp) 对应增加：

```cpp
database_(mysql_config),
messages_(database_),
friends_(database_),
dispatcher_(tokens_, messages_, friends_)
```

C++ 按成员声明顺序构造。先连接数据库，再在同一连接上准备消息和好友语句，最后把存储引用交给分发器。析构顺序相反，分发器与存储先结束，连接后结束。`main` 原有受控退出仍先等待任务收尾，再离开 `Server` 的作用域，所以逻辑任务不会借用已经销毁的存储。

[MessageDispatcher.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/MessageDispatcher.h) 前置声明 `FriendStore`，构造函数增加引用参数，成员增加 `friends_`；`.cpp` 引入完整定义并在初始化列表保存引用。它继续拥有业务访问能力，不拥有连接身份。Session 的构造、成员和 `dispatcher.dispatch(request, user_id)` 调用无需增加参数。

[CMakeLists.txt](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/CMakeLists.txt) 把 `FriendStore.h/.cpp` 加入 `ChatServer` 目标，继续链接已有 `UuchatMysql`。没有增加连接库或新依赖。[main.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/main.cpp) 只更新职责注释，实际配置、密码来源和线程创建不变。

启动顺序也意味着：新版 ChatServer 会在构造阶段准备好友 SQL，必须先创建 `friend_requests` 表，不能等收到第一条申请后再建表。

## 6. 在协议边界取得身份、检查输入、转换存储结果

分发器新增请求 `kSubmitFriendRequest = 2051` 与响应 `kSubmitFriendResponse = 2052`。请求体为：

```json
{"peer_id": 10002, "greeting": "你好，我是 A"}
```

`peer_id` 是目标账号。申请人不在请求契约中，沿用 `dispatch()` 收到的 `user_id`。未认证时，原统一检查会先返回 `2099 / 1005`，不会执行好友 SQL。

认证后，`switch` 新增一个分支：

```cpp
case kSubmitFriendRequest:
    return {handle_submit_friend(request, *user_id, friends_), std::nullopt};
```

这将身份副本传入新增 `handle_submit_friend()`。`std::nullopt` 表示不修改 Session 身份，省略的投递字段为空，所以结果只返回申请人，不调用在线投递。

处理函数先在 JSON 解析边界捕获解析错误，再检查对象、正整数 int64 `peer_id`、字符串 `greeting` 及最多 256 字节。验证消息字段必须存在，但内容可以为空；对方等于自己时返回输入错误。请求即使附带 `requester_id` 或 `sender_id`，这些额外字段也不会替换认证身份。

然后执行：

```cpp
application = friends.submit_request(
    requester_id, peer_id, input["greeting"].get_ref<const std::string&>());
```

传入的验证消息视图依赖本函数的局部 JSON。调用是同步的，JSON 活到存储调用完成；存储只在这次执行中使用消息，并在绑定时构造字符串，没有保存跨异步边界的引用。

存储抛出的 `boost::system::system_error` 在这里转换成新增的 `friend_storage_unavailable = 1011`。存储层不重复捕获，Session 也不重复处理 SQL 错误。目标不存在时使用既有 `recipient_not_found = 1010`。

成功响应为：

```json
{
  "error": 0,
  "msg": "ok",
  "application_id": 7,
  "peer_id": 10002,
  "status": "pending"
}
```

`application_id` 是数据库申请 ID，与错误响应中表示请求类型的 `request_id: 2051` 分开。响应不回显验证消息，只带固定字段、ID 与受表约束的短状态，因此没有增加逐条试装页面逻辑。

| 场景 | 响应 |
|---|---|
| 新申请或重复申请 | `2052 / error=0`，重复时返回原 ID 和状态 |
| JSON 解析失败 | `2099 / 1001` |
| 字段错误、超长或申请自己 | `2099 / 1002` |
| 尚未认证 | `2099 / 1005` |
| 对方账号不存在 | `2099 / 1010` |
| 好友申请数据库操作失败 | `2099 / 1011` |

## 7. 将所有改动串成一次运行过程

A 的 Session strand 解出 `2051`，沿原请求队列取队首，复制已认证的 A 身份，并把请求与身份提交给唯一逻辑线程。分发器检查认证和请求类型，处理函数验证字段，然后调用 `FriendStore`。

第一次 A→B：目标查询找到 B，申请查询为空，INSERT 保存记录，数据库返回申请 ID，处理函数生成 `2052`。重复 A→B：目标仍存在，申请查询找到原 ID 与状态，直接生成成功结果，不修改数据库。两种情况都不依赖 B 的在线连接。

逻辑任务把结果投回 A 的 Session strand，原发送队列编码并发送响应。Session 仍由异步任务捕获的 `self` 保活，数据库与分发器仍由 `Server` 保活。新增存储没有接触 socket、Session UUID 或在线索引，也没有增加新的 post 或线程。

这是一次职责扩展：Server 从间接拥有连接变为直接拥有连接；两个存储分别维护自己的 SQL；分发器增加一种业务。原有 I/O strand、请求顺序、逻辑线程与发送队列继续负责执行边界。

## 8. 启动与本次验证结论

本机已经执行新建表文件。其他已有开发数据库需要先启动 MySQL，再用管理员执行一次；在项目根目录可以使用已有本地管理员选项文件：

```powershell
$schema = Get-Content server/common/mysql/schema/003_friend_requests.sql -Raw -Encoding UTF8
& ./.work/deps/mysql-8.4.7-winx64/bin/mysql.exe `
  "--defaults-extra-file=$PWD/.work/mysql-dev/admin.cnf" `
  --default-character-set=utf8mb4 --execute $schema

cmake --build .work/build/ChatServer-mysql-msvc `
  --config Release --target ChatServer --parallel 4
```

数据库账号、Redis 和服务启动方式继续沿用阶段五出口记录。当前 Qt 的好友申请仍显示占位提示，尚未调用新协议；本单元的功能入口是认证后的 TCP 请求，不能通过 Qt 点击来验收服务端已经收到申请。

本机实际验证：MSVC Release 构建通过；真实 GateServer 注册登录后，通过 ChatServer 保存离线好友申请，核对认证身份、两个 Session 重复提交复用 ID 且不覆盖验证消息、反方向独立，以及 256 字节边界。申请自己、目标不存在、字段错误和非法 JSON 均返回对应错误。ChatServer 正常重启后原申请 ID、状态和正文保留；断开其 MySQL 连接后提交返回 `1011`，Session 仍可回显。

连接所有权调整后，已确认 ChatServer 仍只有 1 条 MySQL 连接，原消息保存、收件查询和双向历史正常。临时账号、申请、消息、Token 和测试服务已清理，新表保留。未增加连接池、自动重连、申请列表、状态处理或好友关系，本单元到此停止。
