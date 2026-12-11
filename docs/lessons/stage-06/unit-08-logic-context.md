# 阶段六单元 8：用 LogicContext 封装串行业务资源

日期：2026 年 11 月 13 日。分支：`stage/06-history-friends`。状态：MSVC 构建及真实服务核心流程通过，待用户验收。

本单元承接单元 7 的好友列表功能，先解决后续增加逻辑线程时的对象归属问题。目标是把“业务提交到哪里”和“该处使用哪些连接、存储及分发器”组织成一个 `LogicContext`，让 Session 只借用这一组资源的统一入口。当前仍是 2 个 I/O worker、1 个逻辑 worker、1 个 LogicContext 和 1 条 ChatServer MySQL 连接。

本单元的验收边界是：资源封装之后，既有认证、消息和好友路径保持可用，同连接请求仍然有序，正常退出仍能等在途业务收尾。没有启用两个逻辑 worker，也没有增加数据库连接或修改协议、SQL、Qt。

## 1. 为什么先整理对象归属

改动前，`Server` 同时直接持有 `tokens_`、`database_`、`messages_`、`friends_` 和 `dispatcher_`，另外保存 `logic_pool_` 引用。创建 Session 时，又把逻辑池和分发器作为两个独立参数传进去：

```cpp
Session(socket, server, logic_pool, id, dispatcher);
```

Session 随后向 `logic_pool` 提交任务，在任务中调用 `dispatcher.dispatch()`。当前逻辑池只有 1 个 worker，所有业务自然串行，所以这套代码可以正常工作。问题在于，这个接口没有表达“执行器和业务资源属于同一组”的关系；如果以后直接把线程数改成 2，两个任务就可能同时进入同一个分发器，进一步访问同一条同步 MySQL 连接及其预处理语句。

只复制分发器也不够：分发器内部保存的是存储引用，复制外层对象不会自动复制数据库连接。若执行器与存储仍由调用方随意组合，也容易把一个执行器的任务交给另一组连接处理。

因此，本次先把依赖收进一个对象，再修改 Server 和 Session 的调用点。修改后的所有权是：

```text
main
  ├─ AsioThreadPool：拥有 io_context 和 2 个 I/O worker
  ├─ thread_pool(1)：拥有 1 个逻辑 worker
  └─ Server
       ├─ Server strand：监听器、sessions_、online_sessions_
       └─ LogicContext
            ├─ 逻辑池上的 strand
            ├─ TokenStore：拥有自己的 Redis 客户端
            ├─ MySqlConnection
            ├─ MessageStore ──借用──┐
            ├─ FriendStore ───借用──┴─ 上述 MySqlConnection
            └─ MessageDispatcher：借用本组 TokenStore 与两个 Store

每个 Session 借用 Server 与它拥有的 LogicContext。
```

Server 仍然通过成员间接拥有这些业务资源，但不再逐个初始化或向 Session 分别传递它们。Session 继续负责连接状态、请求顺序和发送队列；业务入口负责使用自己的资源生成结果。数据库表、业务数据流和在线路由职责保持原样。

## 2. 先建立 LogicContext，表达资源与执行入口的对应关系

新增 `server/ChatServer/include/LogicContext.h`，核心声明如下：

```cpp
class LogicContext final {
public:
    using Executor =
        boost::asio::strand<boost::asio::thread_pool::executor_type>;

    LogicContext(boost::asio::thread_pool& logic_pool,
                 const uuchat::storage::MySqlConfig& mysql_config);

    LogicContext(const LogicContext&) = delete;
    LogicContext& operator=(const LogicContext&) = delete;

    const Executor& executor() const noexcept;
    business::DispatchResult dispatch(
        const protocol::Frame& request,
        std::optional<std::int64_t> user_id);

private:
    Executor strand_;
    auth::TokenStore tokens_;
    uuchat::storage::MySqlConnection database_;
    storage::MessageStore messages_;
    storage::FriendStore friends_;
    business::MessageDispatcher dispatcher_;
};
```

`Executor` 给这个较长的 strand 类型起一个名字。它使用传入逻辑池的执行能力，并为本组业务任务提供串行入口。LogicContext 不创建线程，也不拥有逻辑池；池由 main 持有，并保证比任务活得久。strand 同样不表示一条新增线程，它约束的是经它提交的处理函数不能并发执行。未来若底层池增加 worker，同一个 strand 的任务也不承诺始终运行在同一个物理线程上。

后面几个成员不是互不相关的缓存，而是一条依赖链：`database_` 拥有连接，两个 Store 借用连接并拥有各自的预处理语句，`dispatcher_` 再借用本组存储。把这条链完整放进 LogicContext，才能让“向哪个入口提交”与“访问哪组资源”对应起来。

这里显式禁止复制，是为了避免出现“复制后的 Store 或分发器仍引用原对象成员”的错误理解。当前对象也没有提供移动操作，始终作为 Server 的稳定成员存在。Session 保存的是对它的引用，而不是按请求复制一组连接。

### 构造时先建立依赖，再构造使用者

新增的 `server/ChatServer/src/LogicContext.cpp` 实现构造函数：

```cpp
LogicContext::LogicContext(
    boost::asio::thread_pool& logic_pool,
    const uuchat::storage::MySqlConfig& mysql_config)
    : strand_(boost::asio::make_strand(logic_pool)),
      database_(mysql_config),
      messages_(database_),
      friends_(database_),
      dispatcher_(tokens_, messages_, friends_) {}
```

成员按头文件中的声明顺序构造，而不是由初始化列表的书写顺序决定。首先建立 `strand_`；然后默认构造 `tokens_`，它准备 Redis 客户端配置，当前构造函数不执行 Redis 网络命令；接着 `database_(mysql_config)` 建立 MySQL 连接。连接存在后，`messages_` 和 `friends_` 才能借用它准备语句。最后分发器保存对本组 TokenStore 和两个 Store 的引用。

这些工作仍发生在 main 创建 Server 的启动阶段，并没有异步投递到逻辑 worker。启动配置与连接准备完成后，运行期的业务访问才统一走 LogicContext strand；析构也在 worker 回收之后执行。因此，“业务串行访问”并不意味着构造和析构也必须放进 strand。

销毁时顺序相反：先销毁分发器，再销毁 FriendStore 和 MessageStore，随后关闭 MySQL 连接，最后销毁 TokenStore 和 strand。这样，借用者不会比被借用的资源活得更久。声明顺序在这里直接表达生命周期约束，不只是排版选择。

### executor() 提供提交入口，dispatch() 同步执行业务

接着实现两个入口：

```cpp
const LogicContext::Executor& LogicContext::executor() const noexcept {
    return strand_;
}

business::DispatchResult LogicContext::dispatch(
    const protocol::Frame& request,
    std::optional<std::int64_t> user_id) {
    assert(strand_.running_in_this_thread());
    return dispatcher_.dispatch(request, user_id);
}
```

`executor()` 返回成员引用，调用它不会创建 strand 或线程。Session 用这个引用向 Asio 提交任务；这次借用要求 LogicContext 仍然存在，返回引用本身不会延长它的生命周期。

`dispatch()` 则是同步函数：它不负责再次排队，要求调用方已经进入本对象的 strand，然后直接让分发器完成本次业务并返回 `DispatchResult`。同步 MySQL 调用及事务中的多条 SQL 都在这次任务内部执行；数据库响应慢时会占用当前逻辑 worker，但不会把同步查询搬到 I/O worker。

`assert` 用来表达和检查开发前置条件，它不是互斥锁，也不会把错误调用自动转交给 strand；Release 构建中通常不执行该断言。本次实际的执行约束来自 Session 的 `post(logic_.executor(), ...)`，不能把断言当作线程安全机制。

这里也没有增加一层 `try/catch`。已有分发器继续在能够转换业务失败的位置处理存储错误，LogicContext 只组织执行入口与资源。

## 3. 有了完整资源组，再让 Server 拥有它

`server/ChatServer/include/Server.h` 原先直接包含 Store、TokenStore 和分发器头文件，并分别声明业务资源。本次改为包含 `LogicContext.h`，用一个成员替代原来的逻辑池引用与业务资源成员：

```cpp
LogicContext logic_;
```

这一步没有把数据库交给 Session，也没有把 Server 本身变成业务执行器。Server 仍在自己的 strand 中管理监听器、`sessions_` 和 `online_sessions_`；LogicContext 负责另一组串行业务资源。

对应修改 `server/ChatServer/src/Server.cpp` 的初始化列表：

```cpp
Server::Server(asio::io_context& io_context, unsigned short port,
               asio::thread_pool& logic_pool,
               const uuchat::storage::MySqlConfig& mysql_config)
    : strand_(asio::make_strand(io_context)),
      acceptor_(io_context,
                tcp::endpoint(asio::ip::address_v4::loopback(), port),
                false),
      logic_(logic_pool, mysql_config) {}
```

main 仍把同一个逻辑池和数据库配置传入 Server。区别是 Server 把这两个构造输入交给 `logic_`，由 LogicContext 完成内部依赖的初始化；Server 不再关心两个 Store 和分发器的具体构造顺序。

随后调整 `Server::accept_next()` 中创建 Session 的调用：

```cpp
auto session = std::make_shared<Session>(
    std::move(socket), *this, logic_, std::move(id));
```

accept 成功后，socket 和连接 ID 继续转移给新 Session；Server 和 LogicContext 都按引用借用。接下来仍把 Session 放入 `sessions_` 并启动读取。当前所有 Session 借用同一个 `logic_`，所以这一步尚未实现按连接选择不同资源组。

## 4. 再修改 Session，使提交入口与资源不再分开传递

`server/ChatServer/include/Session.h` 移除逻辑池与 MessageDispatcher 的直接依赖，改为前向声明 LogicContext：

```cpp
class LogicContext;

Session(boost::asio::ip::tcp::socket socket, Server& server,
        LogicContext& logic, std::string id);

Server& server_;
LogicContext& logic_;
```

头文件只保存引用，不需要知道 LogicContext 的内部布局；`Session.cpp` 真正调用它的方法时，再包含 `LogicContext.h`。这样既减少头文件依赖，也把 Session 的接口含义改成“借用某一组业务入口”。

`Session.cpp` 的构造初始化相应变为：

```cpp
: socket_(std::move(socket)),
  strand_(boost::asio::make_strand(socket_.get_executor())),
  server_(server), logic_(logic),
  peer_(socket_.remote_endpoint()),
  id_(std::move(id))
```

这里保存 `logic_` 不会新建 MySQL 连接，也不会复制分发器。Session 自己的 strand 仍来自 socket 的 I/O 执行器，与 LogicContext 的逻辑池 strand 是两个不同的串行边界。

### 从 Session strand 出发，先取本次请求和身份快照

收到完整帧后，原有 `dispatch()` 仍把请求压入 `request_queue_`；只有 `processing_` 为 false 时，才调用 `dispatch_next()`。后者取出队首、设置 `processing_ = true`，再复制当前 `user_id_` 和 Session strand。

这段顺序保持不变，因为 LogicContext strand 只保证业务函数不并发，不能代替“上一条结果已经写回 Session 后，再提交下一条”的连接级约束。比如认证帧后紧接消息帧，第二条必须等认证结果应用到 `user_id_` 后才取得身份快照，否则即使两个业务函数串行运行，第二条仍可能拿到未认证身份。

### 改变业务任务的提交目标，再调用本组分发器

本次 `Session::dispatch_next()` 的主要变化是：

```cpp
boost::asio::post(logic_.executor(),
    [self = shared_from_this(),
     request = std::move(request), user_id, executor,
     &logic = logic_, &server = server_,
     work = boost::asio::make_work_guard(
         executor.get_inner_executor())]() mutable {
        const auto logic_thread = std::this_thread::get_id();
        auto result = logic.dispatch(request, user_id);
        // 原投递与返回流程继续执行。
    });
```

原来向 `logic_pool_` 提交，捕获的是 `dispatcher_` 引用；现在向 `logic_.executor()` 提交，捕获的是同一个 LogicContext 的引用。由这一处调用把执行入口和业务资源关联起来。

`post` 先提交任务，不在当前 Session 回调里直接执行 SQL。逻辑 worker 后续从 LogicContext strand 取得该任务，才进入 `logic.dispatch()`，再进入所属分发器。`request` 移入闭包，由任务拥有帧内容；`user_id` 是此前取得的值快照；`self` 保活 Session，但逻辑任务处理业务时不读取它的连接状态。

`&logic = logic_` 与 `&server = server_` 都是引用捕获，不拥有对象。Server 在 main 中活到 worker 收尾，LogicContext 又是 Server 成员，因此它们在这段任务中可用。不能把这种安全性归因于 `self`：Session 的 `shared_ptr` 不会顺带延长它所引用的 Server 或 LogicContext 的生命周期。

`mutable` 保留原来的作用，允许把值捕获的 `self` 和 work guard 移给下一层任务；业务产生的局部 `result` 也随之移动返回。这里没有新增复制整套业务资源的操作。

## 5. 结果仍沿原来的两个方向返回

`logic.dispatch()` 返回后，业务闭包先遍历 `result.deliveries`，逐个调用 `server.deliver_message()`。这个入口只向 Server strand 提交投递任务；逻辑 worker 没有直接查询在线表。随后清空已经转交的投递动作，再把响应、`self` 和 work guard 投回原 Session strand。

在线通知路径仍是：

```text
LogicContext strand：存储成功，生成 PendingDelivery
  → Server strand：查询接收人的全部在线 Session
    → 目标 Session strand：通知入发送队列
      → async_write
```

发送方的响应则回到发送方 Session strand。若连接已经停止，清除在途标志并丢弃自身响应；若认证成功，先更新 `user_id_`，再等 Server strand 登记在线索引，最后回到 Session strand 发送成功响应、处理下一条请求。普通业务则先将响应入发送队列，再提交下一条请求。这些已有行为没有因封装而改变。

这里存在 3 种不同职责的 strand：Server strand 管连接登记与在线索引；每个 Session strand 管自己的身份、解码器及请求和发送队列；LogicContext strand 管本组同步业务资源。不同 strand 之间可以并行，因此它们需要通过任务和结果交接数据，不能因为名字都叫 strand 就互相直接修改状态。

发送队列也仍然必要：strand 约束处理函数不同时执行，发送队列与 `writing_` 共同约束同一个 socket 只有一个在途写操作。

## 6. 为什么封装后仍能正常退出

本次没有修改 `main.cpp` 的线程数量或退出控制，只更新逻辑 worker 的注释：

```cpp
uuchat::chat::AsioThreadPool io_pool(2);
boost::asio::thread_pool logic_pool(1);
uuchat::chat::Server server(io_context, port, logic_pool, mysql_config);
```

main 先构造池，再构造 Server，因此正常退出时能够先等待任务完成，最后才销毁 Server 及其中的 LogicContext。

收到退出信号后，Server 在自己的 strand 中关闭监听器并请求各个 Session 停止。Session 在自己的 strand 中关闭 socket、清空未提交的请求和待发队列、提交注销，但已经进入逻辑执行队列或正在执行的业务不会被这一步撤销。

这些任务仍持有 `self` 和 I/O work guard。`self` 负责保活 Session；guard 负责防止 I/O worker 因暂时没有网络工作而提前离开 `run()`，使业务完成后投回 Session strand 的任务仍有人处理。二者作用不同，LogicContext 的封装没有替代它们。

main 中的 `io_pool.stop()` 实际释放总 work guard 并 join I/O worker，不是强行调用 `io_context.stop()`。在途逻辑任务完成后，把结果和自己的 guard 一起移回 Session strand；停止的 Session 丢弃响应，该任务释放 guard，排队的投递、关闭及注销任务也自然收尾，I/O worker 才能退出。之后 `logic_pool.join()` 等待逻辑池回收，最终才轮到 Server 和 LogicContext 析构。

因此，代码虽然先等待 I/O worker 再 join 逻辑池，实际仍能让两边在途任务协作收尾。本单元已验证正常退出时等待在途业务完成；若同步数据库调用长期不返回，当前设计仍会等待，没有新增超时取消或自动重连。

## 7. 配套调整与当前边界

完成上述调用链后，`FriendStore.h`、`MessageStore.h` 和 `MessageDispatcher.h` 中的注释改为说明连接归 LogicContext 所有、业务访问由其 strand 串行约束；`MessageDispatcher.cpp` 的资源归属注释同步修改。方法签名、SQL、事务边界和错误响应均保持原样。`CMakeLists.txt` 登记新的 `LogicContext.h/.cpp`，使 MSVC 实际编译并链接这一实现。

本机 MSVC Release 构建通过，真实服务验证了认证与后续请求顺序、消息保存及多连接推送、收件补读和双向历史、好友申请读取与处理及好友列表。ChatServer 仍只建立 1 条应用 MySQL 连接，正常退出能等在途逻辑任务完成；临时数据和测试服务已清理。本次没有修改或重建 Qt。

现在可以沿源码复述完整路径：main 建立线程池，Server 构造一组 LogicContext 资源；accept 后 Session 借用该组资源；完整帧按连接排队，携带身份快照投到 LogicContext strand；分发器用本组存储产生响应和投递动作；通知经 Server strand 路由，响应回 Session strand，再走发送队列。

后续若要真正开启业务并行，还需另一个单元增加独立资源组并设计路由。单个 LogicContext 即使放在多个 worker 上也仍串行；多个 Context 则需要重新审视跨连接写入、好友申请并发与增量游标的提交顺序。尤其数据库自增 ID 的分配顺序不能直接当作多连接事务的提交顺序，因此不能只复制连接、增大线程数就宣称现有补读协议已经安全。本单元先把所有权边界表达清楚，业务并行及其一致性仍待后续处理。
