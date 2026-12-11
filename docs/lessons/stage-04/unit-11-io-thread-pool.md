# 单元 11：用 AsioThreadPool 运行多个 I/O 线程

日期：2026 年 11 月 6 日。分支：`stage/04-chatserver-protocol`。前置提交：`fe03d03`，Session 已将注销集中到 `stop()`。

本单元把 ChatServer 的 I/O 线程管理提取为 `AsioThreadPool`，让 2 个线程共同调用同一个 `io_context.run()`。逻辑池仍是独立的 `boost::asio::thread_pool(1)`，只处理业务函数。Server strand 和 Session strand 在前两个单元中已经建立，本单元开始让它们面对真正的多线程 I/O 执行环境。

## 为什么需要这个线程池

当前程序原本有 1 个 I/O 线程和 1 个逻辑线程。`logic_pool(1)` 的任务运行在它自己的线程池执行上下文中；它不能直接让 ChatServer 的网络回调执行，因为网络回调属于 Server 使用的 `io_context`，只有调用该 `io_context.run()` 的线程才会消费它的就绪任务。

多线程 I/O 的核心不是再创建一个用于业务任务的 `thread_pool`，而是让多个线程共同调用同一个 `io_context.run()`。这样 accept、读完成、写完成、Server strand 和各 Session strand 都进入同一个 I/O 任务队列；不同 strand 之间可以由不同线程并行执行，同一 strand 中的处理函数仍然不会同时执行。

本单元参照用户笔记 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md` 中的 `AsioThreadPool` 思路，但没有复制单例和硬编码硬件并发数。当前线程数固定为 2，作为教学和验收边界；线程池由 `main` 显式拥有，避免隐藏全局状态。它拥有自己的 `io_context`，Server 和 signal_set 都使用这个上下文。

## 1. AsioThreadPool 的对象关系

新增 `server/ChatServer/include/AsioThreadPool.h` 和 `server/ChatServer/src/AsioThreadPool.cpp`。线程池有 4 个核心成员：

```cpp
boost::asio::io_context io_context_;
boost::asio::executor_work_guard<
    boost::asio::io_context::executor_type> work_guard_;
std::size_t thread_count_;
std::vector<std::thread> threads_;
```

`io_context_` 是所有网络异步操作使用的执行上下文；`threads_` 中的每个线程都执行同一个 `io_context_.run()`。因此这不是“每个线程一个 io_context”，而是“一个 io_context 加多个消费者线程”。

构造函数先创建：

```cpp
work_guard_(boost::asio::make_work_guard(io_context_))
```

work guard 向 `io_context` 声明仍有工作，即使当前暂时没有 accept、读或写任务，`run()` 也不会立即返回。否则线程池刚启动时如果任务队列暂时为空，worker 可能直接退出，服务器就失去了后续接收连接的线程。

构造函数只保存线程数，没有立刻启动线程。这样 `main` 可以先取得 `io_context`，构造 Server、登记 signal_set，并设置异常回调；所有捕获的外部引用都已经指向存活对象后，才调用 `start()`。这是本项目相对笔记中“构造即启动”的一个调整，目的是让线程生命周期更容易顺着入口代码复述。

线程数通过：

```cpp
thread_count_(std::max<std::size_t>(1, thread_count))
```

保证至少创建 1 个线程。当前 `main` 传入 `2`，所以 ChatServer 有 2 个 I/O worker；主线程不再调用 `io_context.run()`，而是等待退出信号。进程仍然还包含 1 个逻辑线程和等待信号的主线程，但真正消费网络回调的线程是 2 个 I/O worker。

## 2. start：创建两个共同运行的 worker

`AsioThreadPool::start()` 先保存异常回调，再按线程数创建线程：

```cpp
threads_.emplace_back([this] {
    run();
});
```

每个线程进入同一个 `run()` 成员函数。`run()` 的正常路径只有：

```cpp
io_context_.run();
```

因此两个线程共用 `io_context_` 内部任务队列。某个网络回调完成后，任意一个空闲 I/O worker 都可能执行它。此时：

- Server strand 串行化 `acceptor_`、UUID 生成和 `sessions_`。
- Session strand 串行化单个连接的解码器、socket 状态和发送队列。
- 不同 Session 的 strand 彼此独立，不同连接的回调可以在两个 worker 上并行。
- 逻辑线程仍然只处理独立的 `Frame` 和响应，不直接访问 Session 状态。

Session 代码中已经绑定了读回调、组合写回调，并将业务响应投回自己的 strand；Server 代码中已经绑定了 accept 回调，并将注销任务投回 Server strand。因此本单元没有再修改 Session 或 Server 的状态保护代码，只改变它们运行的 I/O 线程数量。

## 3. stop：先释放 work guard，再 join

`AsioThreadPool::stop()` 的顺序是：

```cpp
work_guard_.reset();
for (auto& thread : threads_) {
    if (thread.joinable()) {
        thread.join();
    }
}
```

收到退出请求后，Server 已经通过 Server strand 关闭 acceptor，并请求各 Session 停止；Session 的 `stop()` 又会提交 Server strand 注销任务。此时释放 work guard，两个 `run()` 会继续消费已经排队的关闭、读取消和注销任务；当没有剩余工作时自然返回，随后 `join()` 等待两个线程结束。

这里没有调用 `io_context_.stop()`。`stop()` 会立即让 `run()` 返回，可能跳过还在队列中的正常关闭任务；本单元先让工作自然耗尽，再回收线程。`join()` 不能省略，因为 `io_context_` 和 Server 都必须等所有 I/O worker 结束后才能销毁。

析构函数再次调用 `stop()`，使线程池即使没有在 `main` 中走到正常结束路径，也会尝试释放 guard 并 join 可 join 的线程。正常路径中显式调用过 `stop()` 后，第二次调用只会看到已经 reset 且不可 join 的对象，不会重复等待。

## 4. main：线程池拥有网络上下文，主线程等待退出

`server/ChatServer/src/main.cpp` 的启动顺序变为：

```cpp
uuchat::chat::AsioThreadPool io_pool(2);
auto& io_context = io_pool.io_context();
boost::asio::thread_pool logic_pool(1);
uuchat::chat::Server server(io_context, port, logic_pool);
server.start();
```

对象关系是：`io_pool` 拥有 `io_context`，Server 借用它；`logic_pool` 是独立业务线程池，Server 也只借用它。局部变量按声明逆序析构时，Server 先销毁，逻辑池随后销毁，I/O 池最后销毁，符合“被借用对象活得更久”的要求。

退出通知使用 `std::promise<void>` 和 `future`。signal_set 的回调运行在 I/O worker 中，收到 SIGINT 或 SIGTERM 后调用 `request_exit()`。这个 lambda 用 `std::atomic_bool exit_requested` 保证只执行一次：

```cpp
if (!exit_requested.exchange(true)) {
    server.stop();
    exit_signal.set_value();
}
```

执行顺序是先请求 Server 停止，再唤醒主线程。主线程从 `exit_future.wait()` 返回后调用 `io_pool.stop()`，释放 work guard 并等待两个 I/O worker 完成所有关闭回调；随后才调用 `logic_pool.join()`。这样业务响应返回任务不会在 I/O 对象已销毁后继续访问 Session。

这里主线程不再运行 `io_context`，因此不会出现“主线程既是 I/O worker 又在等待信号”的两种角色混合。2 个 I/O worker 的职责相同，退出顺序也由线程池统一处理。

## 5. worker 异常：保存后交给主线程报告

异常不能越过 `std::thread` 入口。如果线程函数让异常直接逃出，线程运行库会调用 `std::terminate()`，主线程外层的 `catch` 接不到它。`AsioThreadPool::run()` 在 `io_context_.run()` 外层捕获异常：

```cpp
try {
    io_context_.run();
} catch (...) {
    {
        std::lock_guard lock(error_mutex_);
        if (!error_) {
            error_ = std::current_exception();
        }
    }
    if (on_exception_) {
        on_exception_();
    }
}
```

`error_mutex_` 只保护异常指针的写入和读取；网络状态仍由 Server strand 和 Session strand 保护。第一个发生的异常被保留下来，异常回调调用 `request_exit()`，请求 Server 关闭并唤醒主线程。主线程等待线程池停止、join 逻辑池后调用 `rethrow_if_error()`，再由最外层 `catch` 输出 `Fatal` 并返回失败。

`start()` 在创建线程前保存异常回调，所以 worker 执行异常路径时，回调捕获的 Server、promise 和退出标志仍然存活。当前没有为异常增加重试或恢复策略；I/O 回调异常属于终止服务的边界。

## 6. 验证和当前边界

本轮实际执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
python -B .work/stage04-unit11/verify.py
```

MSVC Release 构建通过。验收脚本在临时端口 `52878` 建立 4 条连接，收到 8 个正确 JSON 回显，其中同一连接连续发送的 3 帧按顺序返回；同一连接的 UUID 保持稳定，EOF、非法消息编号和 Ctrl+C 时的 2 条活跃连接都完成注销，服务器退出码为 0。

线程相关结果也已实际观察：日志记录 2 个不同的 `I/O worker started` 线程 ID，`Response on I/O` 日志出现这两个线程 ID；`I/O worker joined.`、`Logic thread joined.` 和 `ChatServer stopped.` 均出现。结果保存在 `.work/stage04-unit11/result.json`，临时脚本和日志均不提交。

多线程后，Session、Server 等现有日志由多个线程同时写入 `std::cout`，部分业务日志可能出现整行之间的字符交错；这只影响日志可读性和基于日志的观察，不改变 socket、strand 或发送队列的执行约束。本单元只用线程池启动日志和网络回包、退出结果验证线程池行为，没有引入全局日志系统，也没有将交错日志当成严格生命周期证据。

本单元没有运行压力测试，没有测量吞吐或延迟，也没有引入协程、Token 校验或多个逻辑线程。2 个 I/O worker 证明了共享 `io_context` 的多线程执行路径能够运行，不能单独证明所有未来业务状态都没有竞态；后续新增共享状态仍必须明确归属 Server strand、Session strand 或其他同步边界。
