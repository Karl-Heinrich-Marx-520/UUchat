# 单元 10：Server 的 strand 与异步注销

日期：2026 年 10 月 28 日。分支：`stage/04-chatserver-protocol`。前置提交：`35b1210`，Session 停止逻辑已合并到 `stop()` 的 strand 回调中。

本单元只建立 Server 的串行边界：监听、UUID 生成、连接登记、会话表删除和停止遍历统一进入 Server strand。代码已完成并通过下文的最小验证，等待用户阅读和验收。当前仍是 1 个 I/O 线程和 1 个逻辑线程，没有新增工作线程。

## 当前代码为什么还需要 Server strand

修改前，accept 完成回调直接向 `sessions_` 插入 Session；Session 的读终止路径直接调用 `Server::remove_session()` 删除 map 元素；`Server::stop()` 直接关闭 acceptor 并遍历 map。因为当前只有主线程调用 `io_context.run()`，这些操作没有并发执行，本次通过检查源码确认现状，没有重复运行旧版本。

Session strand 只能串行化该 Session 的处理函数。两条不同连接有两个独立的 strand，将来有多个 I/O 线程时，它们可能同时结束读取。如果两个读回调直接删除同一张 `unordered_map` 中的元素，或者删除与 Server 的停止遍历并发，就会访问同一份没有同步的容器。另一个 Session 的 strand 不能解决这个问题。

本次把这些操作都交给 Server 自己的 strand。Server strand 保护监听器、UUID 生成器和会话表；每个 Session strand 保护各自 socket、解码器和发送状态。逻辑线程继续只处理独立消息，不访问这两类网络状态。

用户的 Asio 学习笔记中，会话表注销通过 mutex 保护。本项目选择让注销任务也进入 Server strand，因此不再增加 mutex。串行约束成立的前提是所有相关访问都遵守同一边界，不能以后新增一个绕过 strand 的查询函数又假定 map 自动安全。

## 1. 构造：Server strand 与连接 strand 各自独立

`server/ChatServer/include/Server.h` 新增 `strand.hpp` 和成员：

```cpp
boost::asio::strand<boost::asio::io_context::executor_type> strand_;
boost::asio::ip::tcp::acceptor acceptor_;
```

这里 Server 已直接接收 `io_context&`，所以使用具体的 `io_context::executor_type`，不需要额外封装为 `any_io_executor`。构造函数先执行 `strand_(asio::make_strand(io_context))`，再使用原来的 `io_context` 构造 acceptor，绑定回环地址和端口。

注意 acceptor 仍构造在原始 `io_context` 上，而不是构造在 Server strand 上。本项目使用“accept 完成后在回调参数中取得新 socket”的重载，新 socket 使用 acceptor 的执行器。保留底层 I/O 执行器，再显式绑定 accept 回调，可以避免让新 socket 连同所有 Session strand 的底层调度都套在 Server strand 上，从而把不同连接也间接串行化。每个 Session 随后仍通过自己的 `make_strand(socket_.get_executor())` 创建独立边界。

构造期间对象尚未发布，可以直接初始化成员；正常运行时所有 acceptor 和 map 操作才统一通过 strand。没有修改 Server 的分配方式，Server 仍是 `main` 的局部对象。

## 2. 启动与接受连接：先进入 strand，再操作共享状态

`Server.cpp` 新增 `bind_executor.hpp`、`dispatch.hpp` 和 `post.hpp`。`start()` 改为：

```cpp
void Server::start() {
    asio::dispatch(strand_, [this] {
        accept_next();
    });
}
```

`main` 仍在调用 `run()` 前调用一次 `start()`。这时启动任务等待 I/O 开始执行，不再立即发起第一个 accept。`dispatch` 在执行条件允许时可以直接调用任务，否则安排稍后执行；调用者不能仅凭入口返回认定异步监听已经登记。构造函数此前已经完成系统层面的 bind 和 listen，启动任务负责登记接收连接的异步操作。

`accept_next()` 仍只保持一个待完成的 accept，但完成处理函数包装为：

```cpp
acceptor_.async_accept(
    asio::bind_executor(strand_,
        [this](boost::system::error_code error, tcp::socket socket) {
            // 检查监听状态，处理错误，生成 ID，登记并启动 Session，再续挂 accept。
        }));
```

只在 strand 中发起异步操作，不代表未来完成回调也会自动使用该 strand；所以这里显式绑定完成处理函数。完成后的执行顺序保持原来主流程：

1. 检查 `acceptor_.is_open()`。如果 Server 停止任务先执行，即使成功接收结果已经排队，也直接返回，让本次传入的 socket 释放，不再登记新会话。
2. 非主动关闭时的 accept 错误仍抛出给现有 `main` 边界，没有新增恢复框架或重试循环。
3. 复用 `session_id_generator_` 生成 UUID 字符串，创建 Session，再执行 `sessions_.emplace(session->id(), session)`。生成器状态和 map 插入都在 Server strand 内。
4. 调用 `session->start()`，由 Session 自己的 strand 启动读取；接着调用 `accept_next()`，继续等待下一个连接。

Server strand 不代替 Session strand。接收连接、登记 ID 属于 Server，已建立连接的收发属于 Session。二者共享同一个底层 `io_context`，串行边界却是不同的。

## 3. 注销：把 ID 的所有权一起交给排队任务

头文件的接口从 `remove_session(const std::string& id)` 改为 `remove_session(std::string id)`。Session 中现有的 `server_.remove_session(id_)` 调用不变，传入 `id_` 时复制出参数字符串，随后把该参数移动到 lambda：

```cpp
void Server::remove_session(std::string id) {
    asio::post(strand_, [this, id = std::move(id)] {
        sessions_.erase(id);
        std::cout << "Session removed; session_id=" << id
                  << "; active=" << sessions_.size() << std::endl;
    });
}
```

这里有两个有意安排的变化。首先，调用返回只代表注销任务已提交，真正删除 map 发生在任务执行时；其次，任务拥有自己的字符串，不引用 Session 的 `id_` 或函数参数栈帧。即使 Session 的读回调先结束，ID 仍有效。

`erase(id)` 释放 Server 对该 Session 的强引用。最后一个强引用可能在这里释放，因此对象也可能在注销任务中析构；如果网络或业务返回任务仍持有 `self`，析构则推迟到最后一个任务释放它。注销和析构仍是两个不同事件，不能要求它们发生在同一处。

`post` 保证不会在提交调用中内联执行这段删除逻辑；Server strand 同时保证它与正在执行的停止遍历互斥。选择 `post` 是为了明确让删除等待当前 Server strand 处理函数结束，避免跨 strand 的直接执行形成嵌套调用时修改遍历中的 map。不需要加入一层 `remove_session_on_strand()` 辅助函数，实际逻辑直接留在 lambda 中。

## 4. 停止：跨 strand 发请求，回到 Server strand 才删除

`Server::stop()` 的原有关闭和遍历逻辑整体移进 `dispatch` 回调，没有拆出额外函数：

```cpp
void Server::stop() {
    asio::dispatch(strand_, [this] {
        acceptor_.close();
        for (const auto& entry : sessions_) {
            entry.second->stop();
        }
    });
}
```

收到退出信号后，信号回调调用这个入口。Server strand 中先关闭监听器，再遍历当前会话表，请求每个 Session 停止。Session 的 `stop()` 已经通过自己的 strand 执行，所以这里不直接操作 socket 或 Session 停止标志。

Session 真正关闭后，原有的读完成回调提交实际接收长度，检查停止或错误，调用 `remove_session(id_)`。该调用只排队，等 Server 停止遍历结束后，注销任务才逐个删除 map 元素。关闭待完成的 accept 所产生的回调也进入 Server strand；看到监听器已关闭便返回，不再续挂。

这条路径可以复述为：信号回调 → Server strand 关闭监听并遍历 → 各 Session strand 关闭连接 → 各读终止回调提交注销 → Server strand 逐个删除 ID。不同 Session 的关闭与注销先后顺序不作保证，但不会在同一个 Server strand 处理函数执行期间并发或嵌套修改其 map。

`stop()` 返回不代表所有 Session 都已关闭或析构。当前正常退出继续依靠待完成的 I/O、排队任务及原有业务 work guard 完成收尾，`io_context.run()` 返回后才执行 `logic_pool.join()`。本次没有调用 `io_context.stop()` 强行截断任务，也没有增加等待锁或阻塞 I/O 线程的操作。

## 5. this 的生命周期与本单元范围

Server 的任务仍捕获 `[this]`，它只是指针，不延长对象生命周期。当前正常执行路径中，`main` 先构造 `io_context` 和逻辑池，再构造 Server；Server 活到 `run()` 返回、逻辑线程收尾以后。因此这些排队任务有稳定的所有者，不需要将 Server 改成 `shared_ptr` 或单例。后续增加 I/O 工作线程时，也必须先让工作线程退出并回收，再销毁 Server。

本次只修改 `Server.h`、`Server.cpp` 和本文档。Session 的 `remove_session(id_)` 调用能直接适配按值接口，因此无需修改 Session；客户端、协议、发送队列和逻辑池实现均不在本单元范围内。函数注释更新了 strand 和异步生命周期约束。

## 6. 本机实际验证

使用现有 MSVC / Visual Studio 18 2026 构建目录执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
python -B .work/stage04-unit10/verify.py
```

Release 构建成功。脚本在上单元最小验收基础上，多保留一条活跃连接，用于检查停止遍历多条连接的核心流程。本轮临时端口为 `63019`，结果如下：

- 4 条连接共收到 8 个正确 JSON 回显，其中一次连续发送的 3 帧按顺序返回；同一连接 ID 稳定。
- EOF 注销对应连接后，另一条连接继续回显；消息编号 0 触发既有协议错误并注销对应连接。
- Ctrl+C 时仍存活的 2 条连接均完成注销；创建、登记、注销、析构各 4 次，各阶段 ID 集合相同。
- 逻辑线程完成 join，服务器退出码为 0；没有 Fatal、读失败或写失败日志，唯一协议错误日志来自主动发送的非法编号。

脚本及 `result.json`、`server.out.log`、`server.err.log` 留在本机 `.work/stage04-unit10/`，不提交中间产物。没有运行其他服务、压力或性能测试。本轮继续使用单个 I/O 线程，结果说明现有功能和退出路径正常，不能据此宣称完成了多线程运行验证。下一单元是否启用多个 I/O 线程，等待本单元验收后再决定和实现。

设计参考为根目录 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md` 的 Server 部分；acceptor 与新 socket 的执行器关系核对了本机 Boost 1.91.0 的 `boost/asio/basic_socket_acceptor.hpp`。参考中的 mutex 和共享 Server 所有权没有照搬，选择依据已在正文说明。
