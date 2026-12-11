# 阶段七单元 5：ChatServer 的 MySQL 断线恢复

单元 4 已由用户验收。本单元基于 `6dade1e`，在 `stage/07-presence-concurrency` 完成一个目标：ChatServer 某组 MySQL 连接失效后，后续存储请求能够恢复这组资源，不必重启 ChatServer。恢复包含连接和预处理语句；失败业务不自动重放。

## 1. 从现有架构看问题在哪里

当前 main 拥有 LogicRouter，Router 拥有 N 个 LogicContext；每个 Context 拥有自己的 strand、TokenStore、MySqlConnection、MessageStore、FriendStore、UserDirectory 和 MessageDispatcher。Session 将队首业务交给 Router 轮询选组，并等结果回到自己的 strand 后才处理下一条。多组资源可以并行，同组连接和 Store 串行使用。

旧代码的连接只在 `MySqlConnection` 构造时建立，Store 也只在构造时准备语句。各业务函数捕获 `boost::system::system_error` 并直接返回存储错误，因此客户端能知道失败，Context 却不知道这条连接是否还可用。坏连接仍留在轮询资源组里，后续请求分到它时继续失败。

这里缺的不是更多连接。N 条连接已经存在，增加线程数无法修复其中任何一条。需要在资源所有者处补齐生命周期：发现失效，将资源标记为未就绪；以后有存储请求进入该组时，先建立新数据库会话并准备语句，再执行这个新请求。

修改前后的所有权不变，变化的是异常边界和恢复职责：

```text
原来：Context → Dispatcher → Store → MySQL
                         业务函数捕获数据库异常，Context 不知连接失效

现在：Context [判断是否需要恢复 → Dispatcher → Store → MySQL]
             [统一捕获数据库异常 → 标记失效 → 返回原业务错误]
```

Server 和 Session 的 strand、在线订阅、逻辑线程数量、数据库表、协议编号和 Qt 都不改。公共连接类提供重建数据库会话的能力，只有 ChatServer 的 Context 接入自动恢复策略；GateServer 仍没有运行期间的自动恢复。

## 2. 先把“建立连接”变成可重复调用的操作

`server/common/mysql/MySqlConnection.h` 新增 `MySqlConfig config_` 与公开 `reconnect()`。配置保存一份值，因为原构造函数参数的引用不保证在未来重连时仍存在。密码继续由 main 从环境变量读取，不增加配置文件、命令行密码或日志输出。

`server/common/mysql/MySqlConnection.cpp` 原构造函数里的连接逻辑移入 `reconnect()`；构造变成：

```cpp
MySqlConnection::MySqlConnection(const MySqlConfig& config)
    : config_(config), connection_(context_) {
    reconnect();
}
```

构造时先复制配置，再创建 io_context 和底层 any_connection，最后执行原连接流程。成员仍按声明顺序构造、逆序析构，连接先于其 io_context 销毁；原 `native()` 的对象和返回引用保持稳定，Store 不需要换一条 C++ 对象引用。

`reconnect()` 用 config_ 设置 host、port、username、password、database，沿用 `ssl_mode::require`，最后调用 `connection_.connect(params)`。Boost.MySQL 的 any_connection::connect 会先关闭旧传输并丢弃旧协议状态，再连接、握手和选择数据库；失败时关闭这次传输。因此不需要先用失效连接发送一次额外的正常关闭命令，也没有另造一个 MySqlConnection 对象来破坏 Store 引用。

这里重新建立的是数据库会话，不会恢复旧事务、行锁或旧预处理语句。它只执行一次 connect，没有循环、timer 或后台线程；启动连接失败仍由程序入口报告。

## 3. 连接能重建以后，Store 的语句也必须能重建

服务端预处理语句属于某次数据库会话。C++ 中仍保存着 `boost::mysql::statement`，不代表新连接里还存在同一个语句；甚至不同会话可能复用相同的数字句柄。因此“connect 成功就继续使用旧 statement”不成立。

本单元在以下头文件各增加 `prepare_statements()`：

- `server/ChatServer/include/MessageStore.h`
- `server/ChatServer/include/FriendStore.h`
- `server/ChatServer/include/UserDirectory.h`

对应 `.cpp` 中的构造函数都改成先保存 `connection_` 引用，再调用此函数。原构造初始化列表中的每条 `prepare_statement(SQL)` 移到函数体，赋给原来的 statement 成员；SQL 字段、参数顺序和查询条件没有变化。这样启动和重连复用同一份语句定义，没有把 SQL 复制到 Context。

以 UserDirectory 为例：

```cpp
UserDirectory::UserDirectory(uuchat::storage::MySqlConnection& connection)
    : connection_(connection) {
    prepare_statements();
}

void UserDirectory::prepare_statements() {
    select_id_ = connection_.native().prepare_statement(
        "SELECT id, username FROM users WHERE id = ?");
    select_username_ = connection_.native().prepare_statement(
        "SELECT id, username FROM users WHERE username = ?");
}
```

MessageStore 重建 4 条语句：写消息、读取收件、双向历史、最近会话。FriendStore 重建 8 条：按双方找申请、插入申请、读取申请、按接收人查申请、锁定申请、更新状态、插入好友关系、读取好友。UserDirectory 重建 ID 和用户名两条查询，共 14 条语句。

原 Store 对象和 Dispatcher 对它们的引用都不变，只替换 statement 值。旧会话结束会释放它的服务端语句；本函数限定在初始会话或重新连接后的新会话使用，不在健康连接上周期性重复准备。

如果准备到一半失败，可能已有部分 statement 被替换，但这组资源不能对外执行存储业务。下一步 Context 的就绪标志负责保证：全部准备成功前不使用这组句柄；下一次重试先建立新会话，再从头准备全部语句，旧的半成品随前一个会话结束清理。

## 4. 把数据库异常交还给资源所有者

恢复接口准备好后，需要让 Context 看见实际 SQL 异常。`server/ChatServer/src/MessageDispatcher.cpp` 删除 9 处数据库 `try/catch`：消息保存、收件读取、历史读取、最近会话读取，申请提交、申请处理、申请读取、好友读取，以及用户搜索。

原来是先声明结果变量，再在 try 中赋值、catch 中转换错误；现在直接 `const auto result = store.method(...)`，让数据库异常离开业务函数，进入外层 Context 边界。这里的变量类型仍由同一个 Store 返回值决定，没有改变分页、事务、身份验证、消息大小检查或通知生成条件。

JSON 解析异常仍由原业务输入边界处理，TokenStore 的 Redis 异常仍由认证处理器转换。我们只搬移 MySQL 错误边界，不把所有异常统一吞掉。Dispatcher 不再需要 `boost/system/system_error.hpp`，申请提交的步骤注释也同步说明 SQL 异常交由 Context。

这一处调整必须与后面的 Context 捕获一起使用，否则 SQL 异常会离开逻辑任务。现在业务函数保持“校验输入 → 调用 Store → 处理正常结果 → 构造响应和投递动作”的主流程，Context 集中决定连接是否可恢复。

## 5. Context 用一个就绪标志控制整组资源

`server/ChatServer/include/LogicContext.h` 新增 `bool database_ready_ = true`，更新 dispatch 的职责注释。这个 true 表示构造已经成功完成：数据库连接与 3 个 Store 都已准备好。若启动时中途失败，构造函数会抛出，根本不会得到可用 Context。

这个标志不是持续探测到的实时健康状态。数据库在外部断开时，标志可能暂时仍为 true，直到下一次 SQL 操作发现故障。它表达的是“当前没有已知的失效，且本地初始化完成”，因此无需给每条 SQL 前加一次 ping。

所有访问都在本 Context strand 中，恢复与业务不能并发交错，不需要 atomic 或互斥锁。它描述整组连接和 Store 的就绪状态，也不能只存在公共 MySqlConnection 中：连接类不知道 3 个 Store 的语句是否全部准备成功。

`server/ChatServer/src/LogicContext.cpp` 增加私有文件内辅助函数 `storage_error_for(id)`，把数据库协议映射到既有错误码：

| 协议请求 | 失败码 |
|---|---|
| `2021/2031/2041/2111` 消息保存、收件、历史、最近会话 | `1009` 消息存储不可用 |
| `2051/2061/2071/2081` 好友申请及好友关系业务 | `1011` 好友存储不可用 |
| `2101` 用户搜索 | `1014` 用户目录不可用 |
| 认证、回显、未知请求 | 不属于这个 MySQL 恢复入口 |

这里的名单决定“是否需要 MySQL 资源、错误归属是什么”，不把请求分成读写池，也不改变 Router 轮询。以后增加数据库协议时需要同步补充此映射；非数据库请求无需承担重连等待。

`dispatch()` 仍先 assert 当前处于本组 strand，然后查映射。未认证身份或不依赖 MySQL 的请求直接进入 Dispatcher，让原认证、未认证拒绝、回显和未知协议处理生效。Session 中直接处理的心跳和在线状态本来就不经过这条 SQL 路径。

## 6. 沿一次故障到恢复的执行顺序阅读 dispatch

### 第一次 SQL 故障：只执行一次业务，返回一次错误

资源原来就绪时，直接调用 `dispatcher_.dispatch(request, user_id)`。若 SQL 抛出 `boost::system::system_error`，新增的唯一 MySQL catch 接住它，调用 `boost::mysql::is_fatal_error(error.code())`。

这里的 fatal 意思是“该数据库连接需要重建”，不表示结束进程。网络和 TLS 错误、部分协议错误属于此类，标记 `database_ready_ = false`；普通服务器 SQL 错误通常不会破坏连接，保留原就绪状态。例如中断一条正在执行的查询，不等于断开整条数据库连接。

catch 记录 request_id、恢复是否待处理以及错误码说明，随后返回原 `2099` 帧，携带映射后的错误码、对应存储不可用说明和 request_id。消息仍用 `1009`，好友仍用 `1011`，搜索仍用 `1014`；好友错误文字统一为 `friend storage unavailable`。身份变更为空，投递列表为空，因此失败写入不会生成成功确认或在线广播。

### 后续存储请求：先恢复，再执行这个新请求

下一次请求由 Router 选到本组时，若 `database_ready_` 为 false，try 内按以下顺序执行：

```cpp
database_.reconnect();
messages_.prepare_statements();
friends_.prepare_statements();
users_.prepare_statements();
database_ready_ = true;
```

只有最后一步才能开放业务。在此前任何一步抛出，标志仍为 false；catch 返回当前请求的业务错误，没有循环重试。数据库恢复后，再到来的请求仍可重新触发这条路径。

全部成功后记录恢复完成，继续执行当前这个新请求的 Dispatcher。这个新请求尚未操作数据库，不是失败旧请求的重放；代码中没有保存失败帧或重试队列。未就绪期间没有存储请求时，也不会后台主动重连。

### 为什么事务必须先收尾，再讨论重连

现有 `WriteTransaction` 没有修改。写入中异常发生后，异常离开 Store 前，局部事务对象先析构：尝试 ROLLBACK，回滚失败时关闭底层连接，并保留原异常。之后异常才到 Context。这里不能在事务仍活着时偷偷重连，否则事务析构可能在新会话上回滚另一段操作。

普通查询中断且回滚成功时，连接可继续使用；若回滚本身失败并关闭了连接，后续 SQL 会发现不可用，再进入失效恢复路径。Context 没有假定所有 SQL 错误都等于断连，也不为每种事务错误增加重复恢复逻辑。

COMMIT 附近断线还有单独的语义限制：MySQL 可能已经提交，只是成功响应没有到达业务端。返回存储错误不能承诺“一定没保存”，因此本单元禁止自动重放旧写入。人工再次发送仍可能产生新消息；要消除这种业务重复，需要后续单独设计请求幂等键，连接重建本身解决不了。

## 7. 完整运行路径与并发边界

```text
Session 队首请求 → Router 选择 Context X → post 到 X 的 strand
  → X 就绪：Dispatcher → Store → SQL
  → SQL 发生连接致命错误
  → 局部事务先回滚/关闭，异常到 X
  → X 标记未就绪，返回 2099；Session 继续原结果与队列流程

后续新的存储请求再次分到 X
  → X 先 connect 新数据库会话
  → 重建 MessageStore / FriendStore / UserDirectory 的 14 条语句
  → 标记就绪 → 执行这个新请求 → 原成功响应与通知路径

其他 Context Y 独占自己的连接与 strand，X 的故障不会替换 Y 的资源
认证 / 回显不触发 MySQL 重连，心跳和在线状态继续走 I/O strand
```

恢复仍是同步操作，会占用一个逻辑 worker；其他组资源独立，但线程池的可用 worker 数和排队情况仍决定实际调度。不能把资源独立说成任何故障下都不会互相等待。没有增加连接池借还、专用查询通道、重连退避或异步数据库框架。

## 8. 当前验证与边界

本机 MSVC Release ChatServer 和 GateServer 构建通过。真实 MySQL 验证断开一组连接后另一组查询成功，仅失效连接被替换；查询中断后事务回滚且不重连；在途事务连接被断开后返回一次错误，恢复后没有自动补写失败消息。恢复后的消息、历史、最近会话、好友申请/处理/读取和用户搜索路径正常。

关闭并重启本次验证拥有的开发 MySQL 实例后，ChatServer 不重启即可恢复查询与写入；数据库不可用期间一次重连失败仍返回业务错误，认证、回显和心跳继续可用。正常停服通过，临时账号、业务记录、Token 和测试进程清理，原有服务状态恢复。本单元没有修改 Qt，也没有重做界面验收。

自动恢复只在 ChatServer 启动成功后、业务发现连接失效时工作；启动时 MySQL 不可用仍会退出。GateServer 只复用了公共类构造流程，尚未接入运行期间恢复，MySQL 重启后它仍需单独处理。Redis 恢复、客户端自动重连、同步数据库调用的应用层超时和停服等待上限不在本单元范围，网络黑洞场景没有本轮验证。

本单元结束，等待用户验收。
