# 单元 9：Session 的 strand 串行边界

日期：2026 年 10 月 27 日。分支：`stage/04-chatserver-protocol`。前置版本：`474adfd`，已复用 Server 的 UUID 生成器。

本单元的目标是让每条连接的可变状态始终通过同一个 strand 访问。代码完成并通过下文记录的最小验证，等待用户阅读和验收。本单元保留 1 个 I/O 线程和 1 个逻辑线程，没有启用多线程 `io_context`。

## 1. 当前问题和本次选择

修改前，`Session::start()` 直接调用 `read_next()`，`stop()` 直接关闭 socket；读写完成回调使用 socket 的默认执行器，逻辑响应也投回 `socket_.get_executor()`。因为只有主线程调用 `io_context.run()`，这些路径实际不会同时执行，所以现有 `stopped_`、`writing_` 和队列可以使用普通成员。这是对修改前代码的检查结论，没有另跑旧版本。

以后增加调用 `run()` 的线程时，同一个 `io_context` 中的多个回调可能并发执行。把响应投回该 `io_context`，只能说明回到了网络执行环境，不能单独保证它与这条连接的读、写、停止回调互斥。本单元先把 Session 的串行边界写清楚，再在后续单元处理 Server 的共享状态和 I/O 工作线程。

strand 是执行器的一层串行约束：通过同一个 strand 执行的处理函数不会同时运行。它不创建线程，也不把连接固定到某个线程。不同 Session 拥有不同 strand；今后有多个 I/O 工作线程时，不同连接仍有机会并行处理自己的回调。

参考目录的 Asio 学习笔记采用了“socket 直接构造在 strand 上”的设计。本项目目前由 accept 回调交给 Session 一条已经建立的 socket。为了保留现有构造和接收流程，本次保留 socket 的底层执行器，新增 Session strand，并显式绑定读写回调。没有改造 acceptor、重建 socket 或照搬笔记中的锁和退出方案。

验收条件是 MSVC Release 构建成功，多连接回显、连续多帧响应、断开注销和 Ctrl+C 退出正常，同时从代码上检查各个访问连接可变状态的入口是否经过同一个 strand。单线程运行不能证明多线程下不存在竞态。

## 2. 对象关系：socket、strand、self 和 work guard

`server/ChatServer/include/Session.h` 新增 `any_io_executor.hpp`、`strand.hpp`，并在 socket 后面声明：

```cpp
boost::asio::ip::tcp::socket socket_;
boost::asio::strand<boost::asio::any_io_executor> strand_;
```

`any_io_executor` 是 Asio 对 I/O 执行器的类型封装。外面的 `strand` 负责串行调度，底层执行器仍连接到现有 `io_context`。构造函数在 `Session.cpp` 中依次初始化：

```cpp
: socket_(std::move(socket)),
  strand_(boost::asio::make_strand(socket_.get_executor())),
  server_(server), logic_pool_(logic_pool),
  peer_(socket_.remote_endpoint()), id_(std::move(id))
```

成员实际按头文件中的声明顺序初始化，先接管 socket，才能从它取得执行器并创建 strand。每构造一个 Session，只创建一次 strand。后续复制 `strand_` 会共享同一个串行边界；重新调用 `make_strand()` 则会创建新的边界，不能用多个独立 strand 来保护同一条连接的状态。

构造期间对象尚未发布给其他任务，可以直接取得远端地址并保存 ID；`id()` 只返回构造后不变的 ID，析构也只记录不变的地址和 ID。正常运行期间需要串行保护的是 socket 操作、解码器、接收计数、发送队列、`writing_` 和 `stopped_`。

这几个工具职责不同：strand 约束处理函数的并发执行；回调捕获的 `self` 保证 Session 存活；work guard 保证业务往返期间 `io_context.run()` 不会因没有剩余工作而提前返回；发送队列保证一笔完整帧写完之后才启动下一笔写。一个工具不能替代另一个。

## 3. 启动和停止：先进入 strand，再访问状态

`Session::start()` 现在只有一个入口任务：

```cpp
boost::asio::dispatch(strand_, [self = shared_from_this()] {
    self->read_next();
});
```

Server 仍然先把 Session 放入 `sessions_`，再调用一次 `start()`。捕获 `self` 后，即使任务需要排队，对象也不会提前析构。`dispatch` 在允许直接执行时可以立即调用函数，否则交给执行器调度；因此 `start()` 返回不应被理解为读取一定已经启动。真正的 `decoder_.prepare()` 和读取发起都发生在任务内部。

`Session::stop()` 同样通过 `dispatch(strand_, ...)` 进入 strand，停止逻辑直接写在捕获 `self` 的 lambda 中。回调通过 `self->` 访问连接状态，`self` 保证 Session 活到回调执行完毕。这里不再拆分辅助函数，调度入口和停止流程可以在同一个函数中顺着阅读。

`stop()` 回调的执行顺序为：检查 `self->stopped_` 实现幂等；设置 `self->stopped_ = true`；记录当前队列和写状态；调用 `self->socket_.close()`；弹出 `self->send_queue_` 中的所有待发帧；最后调用 `self->server_.remove_session(self->id_)`，提交一次注销。在途帧仍由写回调独立持有，清空待发队列不会让正在发送的内存失效。重复停止时，回调直接返回，既不会再次关闭连接，也不会重复提交注销。

这里采用 `dispatch` 有一个具体原因：当读回调发现非法帧，回调已经在 Session strand 内，`dispatch` 可以直接执行 `stop()` 中的 lambda，按“标记停止、关闭、清空队列、提交注销”的顺序完成处理。`handle_read()` 的非法帧分支和读终止分支现在都只调用 `stop()`，不再分别调用 `remove_session()`。如果改成 `post`，整个停止任务会留到稍后执行；从 strand 外调用 `stop()` 时，`dispatch` 也可能排队执行，因此不能普遍把 `stop()` 返回当作停止已经完成，更不能认为注销任务已经执行完毕。

对于 Server 主动关闭的路径，`Server::stop()` 遍历会话表并调用各 Session 的停止入口。当前 `Server::remove_session(std::string id)` 已在单元 10 中改为按值保存 ID，并通过 `post()` 将删除任务交给 Server strand；因此 Session 的 `stop()` 只是提交注销，不会在停止遍历中直接删除 map 元素。这是本次集中注销所依赖的现有实现，不能直接套回此前同步执行 `erase()` 的旧版本。

关闭 socket 后，读取消回调仍要执行 `decoder_.commit(bytes)`，结束本次接收并释放回调持有的 `self`，但不再承担首次注销的职责。它再次调用 `stop()` 时，`stopped_` 已经为 true，回调会直接返回。对端 EOF、非法帧、写失败和服务器主动关闭都从 `stop()` 提交注销，不再要求必须等到读回调才能注销。Server 删除 map 中的强引用后，在途读写回调及业务返回任务仍可能持有 `self`，所以注销不等于立即析构。

## 4. 接收和发送：绑定完成回调，而非仅包住发起操作

`Session.cpp` 新增 `bind_executor.hpp` 和 `dispatch.hpp`。`read_next()` 仍先通过 `decoder_.prepare(1024)` 获取尾部接收区，再发起：

```cpp
socket_.async_read_some(
    boost::asio::buffer(writable.data(), writable.size()),
    boost::asio::bind_executor(strand_,
        [self = shared_from_this()](const boost::system::error_code& error,
                                   std::size_t bytes) {
            self->handle_read(error, bytes);
        }));
```

`bind_executor` 把 strand 关联到完成处理函数。只在 strand 中发起读取，并不等于未来回调会自动使用该 strand，因为本项目 socket 的执行器仍是原来的底层 I/O 执行器。显式绑定后，`handle_read()` 中的 `commit(bytes)`、计数累加、`try_pop()`、停止判断和下一次 `read_next()` 都在同一串行边界内执行。

原有接收内存约束仍然成立：异步读取未完成时，不能再扩容解码器或切帧移动其内容。strand 只限制处理函数并发，不会让内核中的异步操作变成同步操作；本项目依然只维持一条读取链，完成后才提交长度、切帧和准备下一次读取。

`write_next()` 的变化是将原来的写回调包装为：

```cpp
boost::asio::async_write(
    socket_, payload,
    boost::asio::bind_executor(strand_,
        [self = shared_from_this(), frame = std::move(frame)](
            const boost::system::error_code& error, std::size_t bytes) {
            // 原有完成处理：writing_ = false，判断停止/错误，续发下一帧。
        }));
```

`async_write` 是组合操作，可能通过多次底层写完成一帧；关联的执行器同时用于它的中间处理和最终完成回调。这样，写进度处理与同一连接的关闭操作也遵守该 strand 的约束。

发送状态仍按原顺序变化：`send()` 将编码帧入队；若 `writing_ == false` 就调用 `write_next()`；后者取出队首帧，把所有权移给写回调，设置 `writing_ = true` 后发起写；完成回调先恢复 `writing_ = false`，再按停止、写错误或正常完成选择返回、停止或继续下一帧。

strand 让“入队、检查、设置状态、完成后的续发”不会并发访问成员，队列和 `writing_` 则跨越整个异步写期间限制写操作数量。即使两个 `send()` 依次执行，它们也可能都发生在第一笔写尚未完成时，因此不能删掉队列。

## 5. 业务往返：复制 strand，把响应投回原连接

`Session::dispatch()` 原来取得 `socket_.get_executor()`，现在改为复制 `strand_`：

```cpp
const auto executor = strand_;
boost::asio::post(logic_pool_,
    [self = shared_from_this(), request = std::move(request), executor,
     work = boost::asio::make_work_guard(executor.get_inner_executor())]() mutable {
        const auto logic_thread = std::this_thread::get_id();
        auto response = business::dispatch_message(request);
        boost::asio::post(executor,
            [self = std::move(self), response = std::move(response),
             work = std::move(work), logic_thread]() mutable {
                // 先检查 stopped_，再记录日志并调用 send()。
            });
    });
```

外层任务仍投给唯一的逻辑工作线程。它只处理独立的 `request` 并生成拥有自身消息体的 `response`，不读取 Session 的解码器、socket 或发送状态。捕获的 strand 副本用于安排返回路径，捕获的 `self` 只被移动到返回任务中。

内层 `post(executor, ...)` 的目的地现在是 Session strand。返回任务先读取 `stopped_`：已停止就丢弃响应，否则调用 `send()`。由于这些状态访问都在 strand 内，后续增加 I/O 线程时，这条业务返回路径也不会与该连接的读写回调并发修改成员。当前 1 个逻辑线程还保持既有业务处理顺序；strand 本身不会替未来多个逻辑线程恢复业务请求顺序。

`work` 的目的地和响应的目的地有意不同：guard 通过 `executor.get_inner_executor()` 保活底层 I/O 工作，响应则必须投给外层 strand。在本机 Boost 1.91.0/MSVC 组合中，直接对 `strand<any_io_executor>` 创建 guard 会触发旧式 `on_work_finished` 接口的编译错误；取底层执行器后构建通过，也准确表达了 guard 负责的 I/O 存活职责。guard 从外层业务任务移动到内层返回任务，跨越整个往返，直到响应发送入队或被丢弃后才释放。

可以用一条请求复述完整顺序：Server 登记连接 → `start()` 进入 strand → 准备尾部并读取 → 绑定 strand 的读回调提交长度、提取帧 → 请求移到逻辑池 → 生成响应 → 响应投回同一个 strand → `send()` 排队 → 绑定 strand 的写回调收尾或续发。读和写可以同时处于等待完成状态，处理它们完成结果的函数则串行执行。

## 6. 实际验证与边界

本轮使用已有 Visual Studio 18 2026/MSVC 构建目录，执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
python -B .work/stage04-unit09/verify.py
```

最终 Release 构建通过。验收脚本复用上一单元的有界检查，在临时端口 `62414` 创建 3 条连接，共收到 7 个正确 JSON 回显，其中同一连接一次发送 3 帧并按顺序收到 3 个响应。同一连接 UUID 保持稳定，EOF 只注销对应连接，消息编号 0 触发原有协议错误并注销，Ctrl+C 停止活跃连接后正常退出，进程退出码为 0。创建、登记、注销和析构各 3 次，各阶段 ID 集合一致；没有 Fatal、读失败或写失败日志。唯一协议错误日志来自脚本主动发送的非法消息编号。

脚本、`result.json` 和服务日志留在本机 `.work/stage04-unit09/`，不提交临时产物。没有运行压力、性能或其他服务的测试；连续多帧检查验证了当前单逻辑线程下的回包顺序，未测量吞吐改善。

单元 9 初次验证时，`Server::sessions_` 仍是单个 I/O 线程访问的 `unordered_map`，Server 的同步边界尚未建立。后续单元 10 已将 acceptor 操作、UUID 生成和会话表登记、注销、遍历归入 Server strand。本次将注销集中到 `stop()`，使用的是该异步注销接口。不同 Session 的 strand 彼此独立，不能共同保护 Server；当前依然没有启用多个 I/O 工作线程，也没有引入 Token 校验或协程。

本单元修改范围仅为 `Session.h`、`Session.cpp` 和本文档。相关 Asio 原理核对了用户笔记 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md`，以及本机 Boost 1.91.0 的 `libs/asio/doc/overview/strands.qbk`、`boost/asio/strand.hpp` 和 `boost/asio/executor_work_guard.hpp`；参考设计与本项目实现的差别已在前文说明。

## 7. 集中注销后的验证（2026 年 11 月 6 日）

本次将 `remove_session()` 移入 `Session::stop()` 的 lambda，删除 `handle_read()` 两个终止分支中的独立注销调用，并同步修改 Session 和 Server 接口注释。前文停止流程已按此实现更新；初次验证记录保留原始结果。

实际执行 MSVC Release 构建命令后，运行 `python -B .work/stage04-unit09-stop-removal/verify.py`。构建通过；脚本复用单元 10 的核心流程，在临时端口 `56338` 建立 4 条连接，收到 8 个正确回显，其中连续发送的 3 帧按顺序返回。EOF、非法编号和 Ctrl+C 时的 2 条活跃连接均正常注销，创建、登记、注销、析构各 4 次且 ID 集合一致，没有重复注销，服务器退出码为 0。结果和日志留在 `.work/stage04-unit09-stop-removal/`。本次未单独触发写失败，也没有启用多线程 I/O。
