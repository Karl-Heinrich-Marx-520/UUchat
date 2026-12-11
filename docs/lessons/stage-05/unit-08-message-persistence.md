# 阶段五单元 8：通过 TCP 保存用户消息

日期：2026 年 11 月 8 日；2026 年 11 月 9 日补充分发器依赖封装。

本单元完成一个明确动作：已登录用户通过 ChatServer 提交文本，ChatServer 把消息写入 MySQL 并返回数据库生成的消息 ID。接收方此时可以离线。该确认表示“服务端已保存”，不表示接收方已收到；读取待收消息、TCP 推送和投递确认留在后续单元。

## 1. 架构变化与职责

单元 7 已让 GateServer 把账号写入 MySQL。原 ChatServer 只校验登录 Token 并回显文本，没有消息存储对象。本次让 ChatServer 复用共同连接库，并新增 `MessageStore` 和 `messages` 表：

```text
GateServer：注册 / 登录 → MySQL users；登录凭据 → Redis
                                      │
                                      ▼
Qt 客户端 → ILV TCP → ChatServer Session strand
                         │
                         ├── 认证请求和消息请求排入同一请求队列
                         │
                         ▼
                    单个逻辑线程
                         │
                    MessageDispatcher
                         ├── TokenStore → Redis 校验 Session 身份
                         └── MessageStore → MySQL 查接收方并写 messages
                         │
                         ▼
                    原 Session strand → 发送响应帧
```

`Server` 拥有 `TokenStore`、`MessageStore` 和 `MessageDispatcher`。分发器借用两个存储，`Session` 只借用分发器。业务操作继续沿用已有的逻辑线程，因此一条 MySQL 同步连接只有一个线程按顺序使用。Session strand 仍只负责连接状态和回包。

最初的自由函数需要 Session 每次传入 `request、user_id、tokens、messages`。11 月 9 日的调整把长期不变的服务引用放进分发器，调用缩短为 `dispatcher.dispatch(request, user_id)`。这次改变的是依赖传递方式：Session 只知道业务入口，分发器负责选择业务及其存储；存储所有权、协议和线程边界保持原有设计。

新增协议使用 `2021` 作为发送请求、`2022` 作为保存成功响应；错误仍使用通用消息 `2099`。消息正文只接收接收方 `recipient_id` 和 `text`。发送方 ID 不从客户端 JSON 读取，而是取 `Session` 已通过 Token 认证绑定的 `user_id_`，避免客户端伪造发送身份。

## 2. 数据表保存什么

新增 [002_messages.sql](../../../server/common/mysql/schema/002_messages.sql) 创建消息表：

| 列 | 用途 |
|---|---|
| `id` | MySQL 自增消息 ID，作为本次保存确认 |
| `sender_id` | 发送方稳定用户 ID |
| `recipient_id` | 接收方稳定用户 ID |
| `body` | UTF-8 文本正文 |
| `created_at` | 数据库写入时间，默认自动记录到微秒精度 |

发送方和接收方分别通过外键关联 `users.id`，所以消息不会指向不存在的账号。`ix_messages_recipient_id_id` 让后续按接收方查找消息时可以从用户 ID 和消息 ID 顺序读取；发送方索引则支持按发送方查询。当前单元没有编写读取查询，索引是本次数据结构为下一步提供的基础。

表使用 InnoDB 和 `utf8mb4`。消息最大请求长度受现有 ILV 帧体上限 1024 字节约束，比 MySQL `TEXT` 的容量小；本单元沿用协议边界，不引入大消息或附件处理。

先前建立的 MySQL 应用账号只有业务数据的 `SELECT/INSERT/UPDATE/DELETE` 权限，不能创建表。首次使用此版本 ChatServer 前，需从管理员客户端执行 schema 文件：

```powershell
Get-Content server/common/mysql/schema/002_messages.sql -Raw |
  ./.work/deps/mysql-8.4.7-winx64/bin/mysql.exe `
    --defaults-extra-file=.work/mysql-dev/admin.cnf
```

这只创建结构，不写入消息。`CREATE TABLE IF NOT EXISTS` 可重复执行，但不会修改已存在表的结构。单元 6 的 `001_users.sql` 仍需先执行过。

## 3. 启动时构造存储与分发器

[MessageStore.h](../../../server/ChatServer/include/MessageStore.h) 声明连接、接收方查询语句和消息插入语句。`MessageStore.cpp` 的构造函数先构造连接，再对同一连接调用 `prepare_statement()`：

```cpp
MessageStore::MessageStore(const MySqlConfig& config)
    : connection_(config),
      find_recipient_(connection_.native().prepare_statement(
          "SELECT id FROM users WHERE id = ?")),
      insert_message_(connection_.native().prepare_statement(
          "INSERT INTO messages (sender_id, recipient_id, body) VALUES (?, ?, ?)")) {}
```

这些操作在服务接收连接之前完成。连接不可用、账号缺少表权限或 schema 尚未准备好时，ChatServer 启动会在构造阶段失败，不会启动后再把每条消息误当成用户不存在。

`main.cpp` 从 `UUCHAT_MYSQL_PASSWORD` 读取同一个本机 MySQL 应用密码，填入 `MySqlConfig` 并传给 `Server`。数据库密码不放到命令行参数或 ChatServer 日志。与 GateServer 不同，ChatServer 同时持有 Redis TokenStore 和 MySQL MessageStore；两个存储的用途不同。

接下来，[Server.h](../../../server/ChatServer/include/Server.h) 按以下顺序声明成员：

```cpp
auth::TokenStore tokens_;
storage::MessageStore messages_;
business::MessageDispatcher dispatcher_;
```

C++ 按成员声明顺序构造对象，因此两个存储先准备好，才轮到分发器。[Server.cpp](../../../server/ChatServer/src/Server.cpp) 的构造列表用 `messages_(mysql_config)` 创建消息存储，再用 `dispatcher_(tokens_, messages_)` 注入已有存储。`TokenStore` 仍使用原有默认构造方式。

[MessageDispatcher.h](../../../server/ChatServer/include/MessageDispatcher.h) 把原来的自由函数替换为一个普通类：

```cpp
class MessageDispatcher final {
public:
    MessageDispatcher(auth::TokenStore& tokens, storage::MessageStore& messages);
    DispatchResult dispatch(const protocol::Frame& request,
                            std::optional<std::int64_t> user_id);
private:
    auth::TokenStore& tokens_;
    storage::MessageStore& messages_;
};
```

它的构造函数只执行 `tokens_(tokens), messages_(messages)`，让成员引用指向 Server 已有的对象，不会复制存储或新建数据库连接。所有 Session 共用这一个分发器；后续确实需要新的业务服务时，在 Server 与分发器之间添加依赖即可，Session 无需逐个传递服务。

监听器接到连接后，`Server::accept_next()` 创建 Session 时只传入 `dispatcher_`。`Session.h` 用前置声明表示它借用的类型，去掉对存储头文件和存储类型的直接依赖；`Session.cpp` 构造函数执行 `dispatcher_(dispatcher)` 保存引用。因此这条对象关系是：Server 拥有存储和分发器，分发器借用存储，Session 借用分发器。

Server 的生命周期覆盖所有 Session 和逻辑任务。正常退出时，main 先停止并 join I/O worker，再 join 逻辑池；因此逻辑任务完成之前，Server、分发器及数据库连接仍然有效。引用只表达借用，不会自动延长被引用对象的生命周期，这个退出顺序仍是使用它们的前提。

## 4. 一条请求怎样到达数据库

客户端先按既有流程通过 `2011` 发送 `user_id/token`。成功后 Session 在 strand 内保存 `user_id_`，并等 Server strand 登记在线索引，才继续处理排队请求。消息请求的处理沿用同一队列，不会越过认证请求提前执行。

客户端发送：

```json
{"recipient_id":10009,"text":"hello"}
```

外层 ILV 消息 ID 是 `2021`。[Session.cpp](../../../server/ChatServer/src/Session.cpp) 的 `dispatch_next()` 先在 strand 中取队首请求，并复制 `user_id_`，再提交逻辑任务。此次调整后，第一次 `post` 的关键部分是：

```cpp
const auto user_id = user_id_;
const auto executor = strand_;
boost::asio::post(logic_pool_,
    [self = shared_from_this(), request = std::move(request), user_id, executor,
     &dispatcher = dispatcher_,
     work = boost::asio::make_work_guard(executor.get_inner_executor())]() mutable {
        const auto logic_thread = std::this_thread::get_id();
        auto result = dispatcher.dispatch(request, user_id);
        // 后续仍把结果、self 和 work 投回原 Session strand。
    });
```

提交时，帧移入任务，身份复制为本次请求的快照，`&dispatcher = dispatcher_` 借用同一个分发器。任务里的 `self` 保活 Session，但逻辑处理不通过它读取连接状态；`work` 仍保活底层 I/O 执行器，以便业务完成后能回到 strand。`post` 只提交任务，真正的 `dispatch()` 调用发生在逻辑线程执行 lambda 时。

长期服务和本次请求的数据要分开理解：`tokens_`、`messages_` 随分发器长期存在；`request`、`user_id` 每次调用单独传入。分发器不保存当前用户，否则多条连接共用它时就可能混淆身份。当前所有分发调用由单个逻辑线程串行执行，Session strand 只串行化各自连接的状态；以后增加逻辑线程时，仍需重新审视共享存储的并发访问。

[MessageDispatcher.cpp](../../../server/ChatServer/src/MessageDispatcher.cpp) 的成员函数 `MessageDispatcher::dispatch()` 保留原来的分发顺序。认证请求先交给 `handle_authenticate(request, tokens_)` 校验；其余请求先检查身份，再按消息 ID 选择业务。未认证时返回 `2099 / 1005`，不会查询数据库；已认证的 `2021` 则调用：

```cpp
handle_send_message(request, *user_id, messages_);
```

这里的 `messages_` 来自构造时注入的引用。内部 JSON 解析、认证校验、回显和消息保存辅助函数继续保留原有职责，调整只收拢分发入口的长期依赖。

`handle_send_message()` 先解析 JSON，并要求 `recipient_id` 是正的 int64、`text` 是非空字符串。解析错误返回 `1001`，字段不符合约定返回 `1002`。请求里的发送方字段即使额外提供也不会被用于身份判定。

接着调用：

```cpp
messages.save_message(sender_id, recipient_id, text);
```

这里的 `sender_id` 来自 Session 身份副本。`MessageStore::save_message()` 首先执行 `SELECT id FROM users WHERE id = ?`：没有结果时返回空值，业务回 `2099 / 1010`。接收方存在时，执行参数化 INSERT：

```cpp
database.execute(
    insert_message_.bind(sender_id, recipient_id, std::string(text)), result);
```

这是一条单独的 INSERT，使用 MySQL 默认自动提交。成功后读取 `result.last_insert_id()`，作为 `optional<int64_t>` 返回。无需在本例手动 `START TRANSACTION`：接收方 SELECT 只是前置检查，消息是否保存由 INSERT 成功与否决定，外键也会约束双方 ID。

逻辑层收到消息 ID 后构造 `2022`：

```json
{"error":0,"msg":"saved","message_id":2}
```

这表示数据库已完成保存。当前代码没有查找接收方 Session，也不会推送给在线接收方；接收方在线状态不影响数据库写入。这就是本单元能够验证“离线可发送”的原因。

逻辑任务随后把 `DispatchResult` 投回原 Session strand。Session 仍检查停止状态，再把响应帧加入原有发送队列。发送队列保证同一 socket 上只有一个在途写操作；本次没有改变帧编码、读取队列或 strand 规则。

## 5. 数据库错误如何与业务结果区分

`save_message()` 用空 `optional` 表示“接收方不存在”；成功时返回消息 ID。Boost.MySQL 抛出的系统错误由 `handle_send_message()` 捕获，转换为 `2099 / 1009`。因此三种情况含义不同：

| 结果 | 返回 | 数据库效果 |
|---|---|---|
| 接收方存在，INSERT 成功 | `2022 / error=0` 与 `message_id` | 消息已提交 |
| 接收方不存在 | `2099 / 1010` | 不插入 |
| MySQL 操作失败 | `2099 / 1009` | 不发送成功确认 |

没有连接池、自动重连、异步 SQL 或请求重试。数据库调用在单个逻辑线程同步执行；数据库慢时，逻辑队列中的后续请求会等待，但 I/O worker 仍可处理网络回调。若客户端没有收到确认就断线，不能仅凭本单元判断服务端是否已经提交；可靠重试与幂等键需要另行设计。

## 6. 本机验证与边界

本机使用 Visual Studio 18 2026 / MSVC x64 Release 配置并构建 ChatServer，原有 `ChatProtocolTest` 通过。实际 HTTP 创建两名临时用户，发送方登录并建立一条 TCP 连接；接收方没有 TCP 连接。发送文本后收到 `2022` 和数据库消息 ID，管理员查询确认发送方、接收方、正文和创建时间均正确。未认证请求返回 `1005`，不存在的接收方返回 `1010`，断开 ChatServer 使用的 MySQL 连接后返回 `1009`，没有成功 ACK 或失败消息行。临时账号和消息均清理，测试服务正常退出。

2026 年 11 月 9 日封装分发器后，MSVC x64 Release 增量构建成功。再次实际验证登录 Token 认证、认证后回显、离线接收方消息保存与数据库内容，以及上述 `1005/1010/1009` 返回，结果均符合原有契约。临时数据已清理，测试服务正常退出；未重复运行协议测试或 Qt 联调。

这次只做服务端协议调用和数据库验收，未修改 Qt 客户端。待后续客户端实现发送界面后再做 Qt 端到端验收。本单元未实现离线消息查询、在线推送、已送达状态、阅读回执、消息去重、好友关系或会话列表。
