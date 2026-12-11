# 阶段六单元 9：两个 LogicContext 实现查询与写入并行

日期：2026 年 11 月 14 日。分支：`stage/06-history-friends`。状态：MSVC 构建与真实服务核心流程通过，待用户验收。

单元 8 把业务资源封装为 LogicContext，但 Server 只构造一个 `logic_`，所有 Session 仍共用它，业务仍然串行。本单元在这份封装之上创建独立的查询、写入资源组，并把逻辑池增加到 2 个 worker，使不同连接的查询与写入能够同时推进。

本单元的边界是：允许查询与写入并行，所有写入继续经过一个 strand；同一连接仍然一次处理一条请求。没有修改协议、SQL、数据库表或 Qt，没有增加连接池、自动重连或多个 ChatServer。

## 1. 从“一个资源组”变成“两个执行入口”

原实现的业务路径是：

```text
所有 Session → 同一个 LogicContext strand → 同一套 Store 和 MySQL 连接
```

即使把逻辑池增加到 2 个 worker，只要任务仍进入同一个 strand，业务就仍然串行。反过来，若只增加执行入口却继续共享原 Store，底层同步连接又会遭到并发调用。因此，这次需要同时修改资源数量、任务路由和 worker 数量。

改动后的结构是：

```text
main
  ├─ I/O 池：2 个 worker
  ├─ 逻辑池：2 个 worker
  └─ Server
       ├─ read_logic_：独立 strand、TokenStore、MySQL、两个 Store、Dispatcher
       └─ write_logic_：独立 strand、TokenStore、MySQL、两个 Store、Dispatcher

Session strand
  请求队列每次只取一条
    ├─ 认证、回显、查询 → read_logic_ strand
    └─ 消息和好友写入 → write_logic_ strand
  结果回原 Session strand，再提交下一条

业务通知 → Server strand 查在线索引 → 目标 Session strand → 发送队列
```

两组资源连接到同一个 MySQL 数据库，读取的仍是写入保存的那些表，没有数据库副本。Context 也不对应固定线程：两个逻辑 worker 共用线程池，每个 strand 内的任务串行，不同 strand 的任务可以分给不同 worker 执行。

本次没有修改 LogicContext 的类定义或内部构造流程。单元 8 已让它完整拥有自己的资源，现在只需要构造两个对象，就得到两套连接、语句、TokenStore 和分发器；不必再单独复制 Store，也不会让两个分发器引用同一组成员。

## 2. 先定义哪些请求可以进入查询入口

原来 Session 只有一个执行目标，不需要区分读写。现在必须先判断请求类别，再提交到相应 Context。这个判断属于业务协议，因此在 `server/ChatServer/include/MessageDispatcher.h` 的消息编号之后新增声明：

```cpp
bool is_read_only_request(protocol::MessageId id) noexcept;
```

对应实现在 `server/ChatServer/src/MessageDispatcher.cpp`，与现有分发代码放在同一业务命名空间：

```cpp
bool is_read_only_request(protocol::MessageId id) noexcept {
    switch (id) {
    case kEchoRequest:
    case kAuthenticateRequest:
    case kReadMessagesRequest:
    case kReadHistoryRequest:
    case kReadFriendRequests:
    case kReadFriendsRequest:
        return true;
    default:
        return false;
    }
}
```

这只是消息编号分类，不解析 JSON、不校验 Token、不访问数据库或 Session。它没有可变成员，多条连接可以直接调用。`noexcept` 表达这个简单分类函数不会抛出异常。

路由对应如下：

| 请求 | 作用 | Context |
|---|---|---|
| `2001` | 回显 | `read_logic_` |
| `2011` | Redis Token 校验 | `read_logic_` |
| `2031` | 收件消息补读 | `read_logic_` |
| `2041` | 双向历史查询 | `read_logic_` |
| `2061` | 好友通知查询 | `read_logic_` |
| `2081` | 好友列表查询 | `read_logic_` |
| `2021` | 保存消息 | `write_logic_` |
| `2051` | 提交好友申请 | `write_logic_` |
| `2071` | 同意或拒绝好友申请 | `write_logic_` |
| 其他编号 | 交给原分发器判定是否支持 | `write_logic_` |

认证成功会改变 Session 身份，但身份修改仍在返回后的 Session strand 中执行。这里将认证放入查询入口，指的是其业务任务只校验已有凭据，不修改 MySQL 业务记录，也不签发 Token。查询 Context 不是数据库权限意义上的只读账号，当前两个 Context 使用相同应用账号；限制来自这份请求路由。

`default` 选择写入入口，是为了让后续新增请求在未明确分类前继续串行执行。未知编号仍由原来的 `MessageDispatcher::dispatch()` 返回业务错误，不会因为路由就变成支持的功能。以后新增一个查询，需同步更新此名单；若已有查询改成会写业务数据，也必须重新检查路由。

## 3. 再让 Server 构造两组独立资源

`server/ChatServer/include/Server.h` 将原成员：

```cpp
LogicContext logic_;
```

改为：

```cpp
LogicContext read_logic_;
LogicContext write_logic_;
```

这两行才真正决定 Server 拥有两个 Context。它们不是同一个对象的两个引用，也不是原对象的复制。

`server/ChatServer/src/Server.cpp` 的构造函数随后分别初始化它们：

```cpp
: strand_(asio::make_strand(io_context)),
  acceptor_(io_context,
            tcp::endpoint(asio::ip::address_v4::loopback(), port), false),
  read_logic_(logic_pool, mysql_config),
  write_logic_(logic_pool, mysql_config) {}
```

main 传入的逻辑池和配置仍只有各一份，但配置是连接参数，不是连接对象。`read_logic_` 先构造自己的 MySQL 连接和语句，`write_logic_` 再独立构造另一套。两个 Context 各自调用 `make_strand(logic_pool)`，得到两个不同的串行入口；它们共享的是线程池的执行能力。

这也解释了为什么本次不需要修改 `LogicContext.cpp`：它的 `dispatcher_(tokens_, messages_, friends_)` 对每一个对象都绑定该对象自己的成员，所以两个分发器不会把引用指向同一套存储。

随后修改 `Server::accept_next()` 的 Session 创建调用：

```cpp
auto session = std::make_shared<Session>(
    std::move(socket), *this, read_logic_, write_logic_, std::move(id));
```

连接建立时不再固定借用一个业务入口，而是同时借用 Server 拥有的两个入口。socket、UUID、`sessions_` 登记和读取启动顺序不变。在线索引也仍由 Server strand 独占访问，两个逻辑 Context 都不能直接遍历它。

## 4. Session 保存两份引用，但仍只提交一个在途请求

`server/ChatServer/include/Session.h` 的构造参数相应变为：

```cpp
Session(boost::asio::ip::tcp::socket socket, Server& server,
        LogicContext& read_logic, LogicContext& write_logic, std::string id);
```

原来的 `LogicContext& logic_` 替换为 `read_logic_`、`write_logic_` 两个引用成员。`Session.cpp` 的初始化列表保存传入引用：

```cpp
server_(server), read_logic_(read_logic), write_logic_(write_logic)
```

每增加一条 TCP 连接，只增加对两个长期对象的借用，不会增加数据库连接。Server 与两个 Context 必须活到这条连接的在途任务完成；main 仍负责保证这个生命周期。

接下来才修改真正决定执行入口的 `Session::dispatch_next()`。前面的队列操作保持原样：取队首、弹出队列、设置 `processing_ = true`，然后复制当前用户身份与 Session strand。在这些步骤之后加入：

```cpp
const bool read_only = business::is_read_only_request(request.id);
auto& logic = read_only ? read_logic_ : write_logic_;
```

这时请求已经成为本连接唯一的在途业务。分类结果只决定它去哪里执行，不会把队列里的后续查询提前拿出来。

`auto&` 使 `logic` 直接引用选中的 Context，没有复制资源。条件运算符只在两个现有对象之间选择，因此 `logic` 与对应成员指向同一对象；它不是临时创建的 LogicContext。

原来的业务提交相应改为：

```cpp
boost::asio::post(logic.executor(),
    [self = shared_from_this(),
     request = std::move(request), user_id, executor,
     &logic, &server = server_,
     work = boost::asio::make_work_guard(
         executor.get_inner_executor())]() mutable {
        const auto logic_thread = std::this_thread::get_id();
        auto result = logic.dispatch(request, user_id);
        // 转交投递动作，再把结果送回原 Session strand。
    });
```

原来提交目标和捕获对象都固定来自 `logic_`；现在提交到局部引用 `logic` 对应的执行器，并捕获同一个对象。这样实际调用的分发器和本次进入的 strand 始终属于同一组资源。

局部引用变量在 `dispatch_next()` 返回后结束，但引用捕获访问的是它所绑定的 Context，对象仍是 Server 的成员，不会因局部引用结束而销毁。闭包中的 `self` 保活 Session；`request` 和 `user_id` 按原规则拥有本次请求与身份快照；work guard 保留在逻辑任务和返回任务之间，继续保证 I/O 收尾能力。

业务 worker 实际执行任务时，`logic.dispatch()` 仍检查开发期 strand 前置条件，再调用本组分发器。查询 Context 使用自己的 Store 和连接，写入 Context 使用另一套；逻辑任务仍不读写 Session 的可变状态。

提交日志增加 `context=read/write`，便于阅读调试日志时辨认路由。它沿用原来的 debug 级别，没有新增运行参数或改变默认日志级别。返回日志中的线程 ID 记录实际执行任务的 worker，不代表 Context 永久绑定这条线程。

## 5. 保留返回链，才能保留跨 Context 的顺序

本次没有修改业务结果的返回路径。分发器产生 `DispatchResult` 后，通知仍通过 `server.deliver_message()` 投到 Server strand，再由在线索引找到目标 Session；自身响应仍投回原 Session strand。

关键在于 `processing_` 不在逻辑任务返回时立即释放，而是等 Session strand 实际接收并应用结果。认证成功还要等 Server 完成在线登记，再发送成功响应、提交下一条请求。

因此，同一连接连续收到“认证 → 保存消息 → 查询历史”时，流程是：

```text
2011 → 查询 Context 校验 Token
     → Session 绑定身份 → Server 登记在线索引
     → Session 发送 2012，再提交下一条

2021 → 写入 Context 保存并提交消息
     → Session 将 2022 入发送队列，再提交下一条

2041 → 查询 Context 读取历史
     → Session 将 2042 入发送队列
```

后面的查询即使使用空闲 Context，也必须等前面的写入完成。这样，客户端在同一连接先写后查，查询才能在提交之后执行；发送队列也保持响应顺序。其他 Session 的独立查询没有这个依赖，可以在写入等待数据库时使用另一个 worker 推进。

这次获得的是“不同连接的读写可以并行”，不是让同一连接的请求乱序执行。查询 Context 内部仍然串行，一条慢查询也会拖住其后的认证和查询；所有写入则仍共享唯一写入入口。

## 6. 继续保留单一写入入口的原因

好友申请提交包含“先查已有申请，再决定是否插入”，处理申请包含“先读当前状态，再开启事务修改”。此前它们依靠唯一逻辑线程保证没有另一个写任务插入中间。现在逻辑 worker 虽然增加到 2 个，但这两类业务都进入 `write_logic_`，仍由同一个 strand 完整执行。

因此，`FriendStore.cpp` 的两处注释改成说明“唯一写入 Context”的约束，`MessageDispatcher.cpp` 保存申请处的注释同步更新。SQL、条件判断和事务没有改动：另一个查询连接可以读取数据库，但不会替另一条请求修改申请状态。这个保证仅适用于当前单个 ChatServer 的统一写入路径，不应推广为多个服务实例也已安全。

消息保存同样只从一个连接依次执行。若某次保存还未结束，后面的消息写入就尚未开始，查询入口可能暂时读不到当前在途消息，但不会因为本次改造而遇到两个 ChatServer 写连接提交乱序、让较高消息 ID 越过较低未提交消息的问题。

查询连接没有被本次代码开启长期事务，当前使用原有自动提交查询。一次请求读到的是其查询可见的已提交内容；写入正在执行时，它可以返回之前的状态。已有客户端继续负责合并查询与实时推送，协议没有新增“所有连接共享同一个时刻”的保证。本机也验证了写入完成后，同连接后续查询和另一连接的新查询能够读到已保存消息。

以后若放开多个写入入口，仍需重新设计好友申请的竞争处理和消息增量游标，不能沿用这里的单写前提。

## 7. 最后增加 worker，并保留受控退出

有了两个独立资源组和路由，再修改 `server/ChatServer/src/main.cpp`：

```cpp
uuchat::chat::AsioThreadPool io_pool(2);
boost::asio::thread_pool logic_pool(2);
uuchat::chat::Server server(io_context, port, logic_pool, mysql_config);
```

本次只把逻辑池的 worker 数从 1 增加到 2，I/O 池仍是 2 个 worker。两个 Context 的任务才有机会同时执行；如果仍只有 1 个逻辑 worker，独立连接也无法让两个同步业务任务同时推进。

入口注释和启动日志同步说明“两条 I/O 线程、两条逻辑线程、独立读写 Context”；退出日志由 `Logic worker joined` 改为 `Logic workers joined`。线程数变了，退出算法没有变化：停止监听和 Session 后，释放 I/O 总 work guard，等待各 Session 的在途任务返回并释放各自 guard，再 join 逻辑池，最后销毁 Server。

两个 Context 都由 Server 持有，也都在这次 join 之后销毁，所以增加一组资源不需要新增共享所有权或手工删除。每组内部仍按“分发器 → Store → 连接”的逆依赖顺序析构。若同步业务一直不返回，当前退出仍会等待，没有增加强行取消或自动重连。

## 8. 已验证结果与本单元出口

2026 年 11 月 13 日的 MSVC Release 构建与真实服务验证通过。ChatServer 建立 2 条独立应用 MySQL 连接；写入进入实际数据库锁等待时，另一条连接仍完成认证及消息、历史、申请和好友查询。同 Session 后续查询没有越过写入，其他写入继续串行，提交后的消息可被后续查询读取。

消息保存、多连接推送、好友申请重复提交、双连接处理同一申请及冲突响应保持正常；正常退出能够等待在途写入完成后回收线程。临时数据、Token、锁和测试服务已清理。本次没有修改或重建 Qt，没有做吞吐压测，也没有验证多个写入入口。

读代码时可以抓住这条因果链：先明确查询名单，再让 Server 创建两组资源，把它们借给 Session；Session 只对当前队首请求选择入口，业务在对应 Context strand 使用自己的连接，结果回原 Session strand 后才推进下一条；最后由 2 个逻辑 worker 提供实际并行能力。单元 8 解决“资源归谁”，本单元解决“请求如何使用两个独立资源组”。
