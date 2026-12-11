# 阶段六单元 11：用 LogicRouter 配置业务并发

日期：2026 年 11 月 15 日。分支：`stage/06-history-friends`。状态：MSVC Release 构建与真实服务核心流程通过，待用户验收。

本单元把单元 9 的 `read_logic_`、`write_logic_` 合并为 `LogicRouter`，用一个并发数创建等量的逻辑 worker 和独立业务资源组。Session 构造时只接收一个 Router 引用；查询、写入、认证和回显都可以进入任意 Context。同一连接继续一次处理一条请求，不改协议、数据库表、存储 SQL 或 Qt。

## 1. 为什么先完成事务，再放开业务入口

单元 8 先把 strand、TokenStore、MySQL 连接、MessageStore、FriendStore 和 MessageDispatcher 封装为一个 `LogicContext`，解决“这一组资源归谁、怎样保证连接不被并发调用”。单元 9 创建两个 Context，查询和写入分别进入一个 Context，两个逻辑 worker 才能让读写同时推进；但两个查询仍要排队，两个写入也仍要排队。

单元 10 在 `MessageStore`、`FriendStore` 内加入事务：写入前按 ID 升序锁住双方账号行；消息、申请在取得锁后才分配 ID；处理申请在锁内重新读取最新状态，并把状态和好友关系共同提交。它解决“不同写入连接互相竞争时，数据和游标是否正确”。本单元建立在这些修改之上，只调整资源数量、所有权和路由，沿用已经完成的事务路径。

原来 Server 拥有两个固定用途的 Context，Session 必须知道读写分类。现在 main 拥有一个 Router，由 Router 拥有 N 个 worker 和 N 个完整 Context；Server 与 Session 借用 Router，Session 每次只向 Router 要一个执行入口。存储类继续只在所属 Context 的 strand 中使用，跨 Context 的写入协调则交给数据库事务。

```mermaid
flowchart TD
    M["main"] --> I["AsioThreadPool：2 个 I/O worker"]
    M --> R["LogicRouter：N 个逻辑 worker"]
    M --> S["Server：监听、Session 所有权、在线索引"]
    R --> C0["Context 0：strand、独立连接、Store、Dispatcher"]
    R --> C1["Context 1：strand、独立连接、Store、Dispatcher"]
    R --> CN["其余 Context，共 N 组"]
    S -. 借用 .-> R
    S --> X["Session：请求队列、身份、发送队列"]
    X -. 每次选择入口 .-> R
```

图中的 N 是 worker 数，也是 Context 数、ChatServer MySQL 连接数，不是客户端连接数。多个 Session 复用这些 Context。Context 与某条 worker 不固定绑定：同一个 Context 的不同任务可以先后由不同 worker 执行，但它的 strand 保证整次同步业务不重叠；不同 Context 才有机会同时使用各自连接。

## 2. 先创建能拥有 N 组资源的 Router

新增 `server/ChatServer/include/LogicRouter.h` 与 `src/LogicRouter.cpp`，并把两者加入 `server/ChatServer/CMakeLists.txt` 的 ChatServer 源文件清单。Router 的核心成员按以下顺序声明：

```cpp
boost::asio::thread_pool pool_;
std::vector<std::unique_ptr<LogicContext>> contexts_;
std::atomic_size_t next_ = 0;
```

`pool_` 提供执行线程；`contexts_` 独占拥有各组资源；`next_` 只记录轮询序号。这里使用 `unique_ptr` 是因为资源只属于一个 Router，不需要共享所有权。它也让 Context 保持固定对象地址，避免移动 Context 后，Store 和 Dispatcher 的引用仍指向原位置。`LogicContext` 本身继续禁止复制，Router 也删除复制构造和复制赋值。

构造函数接收 `concurrency` 和 MySQL 配置，先创建线程池，再逐个创建 Context：

```cpp
LogicRouter::LogicRouter(std::size_t concurrency,
                         const MySqlConfig& mysql_config)
    : pool_(std::max<std::size_t>(1, concurrency)) {
    const auto count = std::max<std::size_t>(1, concurrency);
    contexts_.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        contexts_.push_back(std::make_unique<LogicContext>(pool_, mysql_config));
    }
}
```

以上片段省略了配置类型的命名空间，完整代码见源码。与现有 `AsioThreadPool` 的构造约定一致，类接口把 `0` 当成 `1`；命令行接口则要求正整数，避免用户把“0 个 worker”误当成关闭业务。

`reserve(count)` 只给指针容器预留容量，真正创建资源的是循环里的 `make_unique`。每次调用原有 `LogicContext` 构造函数，都会创建新的 strand、TokenStore 客户端、MySQL 连接、预处理语句和分发器，分发器引用的是这一组自己的 Store。配置相同表示连接到相同数据库，不表示共享一个 C++ 连接。Context 构造时连接 MySQL；TokenStore 仍按原实现按需访问 Redis。

线程池虽然在构造时已经启动 worker，但这时还没有 Session 或业务任务。只有 Router 构造完成、Server 启动后，I/O 回调才会选择资源，因此 `contexts_` 的构造过程不与业务访问并发。运行期间不增删 Context，也不提供动态调整并发数的接口；修改并发数需要重启服务。

## 3. 用 next() 选择资源，不在 Router 里处理业务

原来 Session 根据消息 ID 选择 read 或 write。现在 Router 对请求类型没有要求，只提供一个线程安全的轮询入口：

```cpp
LogicContext& LogicRouter::next() noexcept {
    const auto index =
        next_.fetch_add(1, std::memory_order_relaxed) % contexts_.size();
    return *contexts_[index];
}
```

`fetch_add` 返回递增前的序号。若 N 为 4，正常轮询顺序就是 `0、1、2、3、0……`。多个 I/O worker 可以同时调用，因此序号需要原子操作；`memory_order_relaxed` 足够表达“安全分配序号”，这里不靠这个计数发布 Context 或业务结果。资源在启动 I/O 前已完整构造，数据库访问仍由各自 strand 约束。

函数返回的是长期 Context 的引用，不创建资源，不执行 SQL，也不会把它标记为调用者独占。调用者必须把业务 post 到返回对象的 `executor()`；两个请求即使选中同一 Context，仍会在该 Context 的 strand 排队。

`size()` 返回 `contexts_.size()`，供启动日志显示实际资源数量。容器在构造后不变，因此读取数量不需要额外互斥量。`next()` 返回的引用必须在 Router 存活期间使用，不能保存到比 Router 更长寿的对象中。

轮询的取舍是实现简单、请求分配清楚，但它不检查哪个 Context 空闲：某个 Context 正在慢查询或等数据库锁时，分到它的后续任务仍会排队，即使另一组暂时空闲。当前单元不增加负载统计、最短队列或工作窃取；它提供的是多个资源组的并行能力，不承诺每个请求都立即找到空闲资源。

## 4. 再把 Router 从 main 借给 Server 与 Session

原来 `Server.h` 包含 `LogicContext.h` 并直接拥有两个 Context。现在它改为前置声明 `LogicRouter`，仅保存 `LogicRouter& logic_router_`。头文件直接包含 `MessageDispatcher.h`，取得它本来就需要的 `PendingDelivery` 类型，不再借助 Context 的间接包含取得这些声明。

`Server.cpp` 的构造函数从“接收逻辑池和配置、构造两组资源”改成“接收一个已构造的 Router、保存引用”：

```cpp
Server::Server(asio::io_context& io_context, unsigned short port,
               LogicRouter& logic_router)
    : strand_(asio::make_strand(io_context)),
      acceptor_(io_context,
                tcp::endpoint(asio::ip::address_v4::loopback(), port), false),
      logic_router_(logic_router) {}
```

这时 Server 负责的仍是监听、连接所有权与在线索引。它不复制 Router，也不为每个 Session 新建数据库连接。`accept_next()` 创建 Session 时，把同一个 Router 引用传下去：

```cpp
auto session = std::make_shared<Session>(
    std::move(socket), *this, logic_router_, std::move(id));
```

`Session.h` 的构造声明与成员随之从两个 Context 引用改为一个 Router 引用；`Session.cpp` 包含 `LogicRouter.h` 并在初始化列表保存 `logic_router_(logic_router)`。socket、UUID、远端地址和 Session strand 的构造顺序及含义都保留。新增 TCP 连接只增加一个借用，不增加 Context 数。

## 5. 最后替换 Session 中真正决定路由的两行代码

`Session::dispatch_next()` 前半段继续取出队首、弹出请求并设置 `processing_ = true`，再复制当前身份和 Session strand。删除读写判断后，选择入口变为：

```cpp
auto& logic = logic_router_.next();
boost::asio::post(logic.executor(),
    [self = shared_from_this(),
     request = std::move(request), user_id, executor,
     &logic, &server = server_,
     work = boost::asio::make_work_guard(
         executor.get_inner_executor())]() mutable {
        auto result = logic.dispatch(request, user_id);
        // 后续仍转交通知，并把结果与 guard 投回 Session strand。
    });
```

这是关键调用片段，省略部分与原有返回链一致。`auto& logic` 绑定被选中的 Context，不复制连接；提交目标与 lambda 捕获始终指向同一组资源。局部引用变量离开 `dispatch_next()` 后，Context 本体仍由 Router 持有，因此后续异步业务可以使用它。`self` 保活 Session，移动捕获的 `request` 拥有本次帧，`user_id` 是提交时身份副本，业务任务不访问 Session 的可变成员。

逻辑 worker 真正执行时，先在对应 Context strand 调用 `logic.dispatch()`，再由其 MessageDispatcher 调用本组 TokenStore 或 Store。通知仍通过 Server strand 查在线索引，再转到接收方 Session strand；自身结果仍回原 Session strand。日志删除 `context=read/write` 字段，保留 Session ID 和消息 ID，因为固定读写用途已经不存在。

返回链中的顺序控制没有删掉。认证完成后，仍先绑定身份、登记在线索引，再发送成功响应并推进下一条；普通结果路径仍先清除 `processing_`，再让本次响应入发送队列，随后调用 `dispatch_next()`，这些动作在同一个 Session strand 回调内完成。停止中的连接丢弃自身响应，不再启动排队请求。

因此，同一 Session 可以依次在 Context 0 认证、Context 1 写入、Context 2 查询，但它们不会同时运行：写入事务提交后才返回结果，结果应用后才提交查询，该连接上的后续查询不会越过这一顺序。其他 Session 没有这个连接内依赖，可以在其他 Context 上同时执行业务。

原来 `MessageDispatcher.h/.cpp` 的 `is_read_only_request()` 声明和定义已删除。现在无需维护另一份读写消息名单，未知编号也照常到分发器返回原有错误。好友申请处理处“唯一写入 Context”的旧注释同步改为“存储事务协调并发”，说明单元 10 的事务承担了这项保证。没有改变 Dispatcher 的业务分支或返回结构。

## 6. 让一个启动参数决定资源与执行线程数量

`main.cpp` 删除直接创建 `boost::asio::thread_pool` 的代码，包含 `LogicRouter.h`。原有端口参数保留，新加可选的第二个参数，默认并发数为 `2`。参数使用已有的 `from_chars` 风格解析，拒绝空值、非整数、溢出和 `0`；校验发生在连接数据库、创建线程之前。

完成密码与 MySQL 配置读取后，构造顺序变为：

```cpp
uuchat::chat::AsioThreadPool io_pool(2);
auto& io_context = io_pool.io_context();
uuchat::chat::LogicRouter logic_router(concurrency, mysql_config);
uuchat::chat::Server server(io_context, port, logic_router);
server.start();
```

先有 I/O 执行上下文，再有 Router，最后有借用 Router 的 Server。N 只传给 Router，由它同时创建 N 个 worker 和 N 个 Context，不再分别配置线程数、连接数而意外不匹配。I/O worker 数仍为 `2`，与逻辑并发数是两项不同配置。启动日志通过 `logic_router.size()` 显示实际数量。

已经设置原有 `UUCHAT_MYSQL_PASSWORD` 后，可在项目根目录运行：

```powershell
# 默认端口 14514，默认 2 个逻辑 worker / Context。
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe

# 指定端口 14514，4 个逻辑 worker / Context。
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe 14514 4
```

每增加一组都会增加一条 MySQL 连接和一套存储资源，N 不是越大越好。实际并行度还受任务分布、数据库锁及数据库处理能力约束；涉及相同用户的写入仍按单元 10 的用户行锁串行。当前所有 Context 使用同一个 MySQL 实例，未增加读副本或数据库读写分离。

## 7. 退出必须先等待业务，再销毁业务资源

Router 拥有 pool 和 Context 后，不能只依赖 `thread_pool` 的默认析构：成员按声明逆序析构，`contexts_` 会早于 `pool_` 销毁，仍在执行的业务届时可能借用已失效资源。最初提交提供了公开 `join()`，main 显式调用一次，析构时再调用一次。按用户后续手动调整，当前已删除公开接口，由 `LogicRouter::~LogicRouter()` 直接执行 `pool_.join()`，在进入成员销毁前结束 worker；main 不再调用 `logic_router.join()`。

正常退出继续沿现有流程：信号请求 `server.stop()`，Server strand 关闭监听并让各 Session 停止；main 的 `io_pool.stop()` 释放总 work guard 并等待 I/O worker。它不会强行取消已提交的同步 SQL，因为每个在途业务仍持有自己的 I/O work guard。SQL 完成后，业务先投递通知，再把结果和 guard 交回 Session strand；已停止的 Session 丢弃自身响应，回调结束才释放 guard。

等这些任务与注销完成，I/O worker 才能自然结束。main 的 `io_pool.stop()` 返回后，正常路径中访问 Server 与 Session 的业务往返已经结束；随后按局部变量的逆序销毁 Server、Router 和 I/O 池。Router 的析构体等待逻辑 worker，之后才销毁 Context。删除公开接口也避免了服务运行中途误调用 join 后继续投递新请求。

这次没有新增强行取消同步 SQL、数据库自动重连或 I/O worker 异常退出修复；正常退出仍可能等待在途 SQL 返回。Context 的生命周期由析构中的 join 保证，正常路径中 Server 的生命周期仍依赖前述 I/O work guard 与收尾顺序。main 的日志只说明 I/O 已停止、逻辑 worker 将在 Router 析构时回收，不提前宣称已经 join。

## 8. 已验证结果

2026 年 11 月 15 日 MSVC Release 构建和真实 GateServer、Redis、MySQL、ChatServer 联调通过。配置为 `1` 和 `4` 时分别创建 `1` 条、`4` 条 ChatServer MySQL 连接；单进程中两个无共同用户的写入同时进入数据库等待，其中一个完成时另一个仍能等待，第三个 Context 可查询；两条历史查询也在独立连接同时执行。同 Session 的认证流水和先写后查保持顺序，重复好友申请与相反处理结果一致，正常退出会等待两个在途写入完成后回收 Router。临时数据、Token、锁与测试服务已清理。

本单元没有改表或协议，也不需要重建 Qt；没有执行吞吐压测。读代码时沿这条路径即可串起整个改造：main 用 N 构造 Router，Router 创建 N 个独立 Context，Server 把同一个 Router 借给 Session，Session 只对当前队首请求选一次入口，业务在对应 Context strand 执行，结果回 Session strand 后才推进下一条，退出则先完成这些往返再销毁资源。
