# 阶段 4 单元 7：独立逻辑线程与消息交接

日期：2026 年 10 月 25 日。分支：`stage/04-chatserver-protocol`。单元 6 已由用户确认理解，本单元由用户明确授权开始。

本单元保持 `2001` 请求、`2002` 成功响应、`2099` 错误响应以及 JSON 字段不变，只把既有 `dispatch_message()` 移到独立线程。目标是能复述：请求数据交给谁、代码在哪条线程执行、响应怎样回到连接，以及业务未结束时如何停止程序。本轮不引入 strand、多线程 io_context、Token 或客户端改造。

## 开始前的实际状态与本单元选择

开始时 HEAD 为 `59f5f45`，工作区干净。读取根目录 AGENTS.md、阶段三出口、单元 6 文档及 ChatServer 的实际源码和 MSVC 配置。源码显示 `handle_read()` 直接调用同步分发，等响应入发送队列后才继续收取下一批数据；这次修改前检查来自代码，没有另启旧版本模拟慢业务。

对照了 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md` 的 LogicSystem、业务线程和退出顺序。本项目复用它“消息移交业务线程，再把响应送回网络执行器”的关系，但不复制单例、手写互斥队列、条件变量或完整线程池框架。短 JSON 处理本身不要求独立线程；这里为后续可能耗时的业务建立可验证的交接路径，并用临时暂停点观察差异。

本轮使用 `boost::asio::thread_pool logic_pool(1)`，它构造时启动恰好 1 个工作线程并提供任务队列。虽然类型名叫 pool，本单元并没有多个业务线程。主线程仍是唯一调用网络 `io_context.run()` 的线程；网络 I/O 多线程并未开启。

本机使用 Boost 1.91.0。核对了本地 `boost/asio/thread_pool.hpp` 的 join 约定、`impl/thread_pool.hpp` 的 post 调度和 `impl/thread_pool.ipp` 的工作线程异常边界。官方接口参考：<https://www.boost.org/doc/libs/1_91_0/doc/html/boost_asio/reference/thread_pool.html>。实现与本轮验证以本地实际版本为准。

## 对象关系：线程不等于 Session 所有权

`main` 按顺序创建 io_context、logic_pool、Server，Server 借用逻辑池，接受连接后将同一池引用传给 Session。退出时逆序销毁，所以声明顺序保证正常流程中 io_context 活得最久。Server 不拥有或停止逻辑池，线程回收由 main 负责。

```text
main / 唯一 I/O 线程
  io_context
  logic_pool(1) -----------------------> 唯一逻辑线程
  Server（借用 logic_pool）                 任务队列
    sessions_ -> Session                   请求 Frame
                  socket_                  self（只持有/移动，不读成员）
                  decoder_                 I/O executor 副本
                  send_queue_              I/O work guard
                  writing_, stopped_              |
                         ^                        | dispatch_message(request)
                         |                        v
                         +---- post 响应 Frame 回 I/O
```

Server 的集合、网络回调、业务任务和响应返回任务都可能持有 Session 的 shared_ptr；注销集合不等于立即析构。logic_pool 在整个服务期间存在，不随某一连接结束而销毁。Session 保存的池引用不延长池生命周期，这是 main 保证的依赖关系。

## 按执行顺序阅读代码

### 1. main 创建唯一逻辑线程，再让网络开始运行

`src/main.cpp` 在 io_context 后新增 `boost::asio::thread_pool logic_pool(1)`，将它作为引用传给 Server。Server.h / Server.cpp 扩展构造参数并保存引用；accept 成功时传给 Session，原来的监听、连接登记和 read 启动顺序保持不变。

线程池启动不表示业务已经执行。必须等某条连接取出完整 Frame，才会提交实际任务。main 仍只有一次 `io_context.run()`，线程日志中的 `I/O thread=...` 对应主线程，而不是 logic_pool 的工作线程。

### 2. handle_read 移走完整请求，不等待业务

`src/Session.cpp` 的原路径是“同步分发得到响应，再 send”，现在改成 `dispatch(std::move(*frame))`。FrameDecoder、prepare/commit、半帧保存和 ProtocolError 处理都不变。

`dispatch` 按值接收 Frame，`std::move(*frame)` 将消息体 string 的所有权移入参数，随后再移入任务捕获。读回调中的 optional 结束时销毁的是已经移走消息体的对象，任务并不引用它，因此读取下一帧或扩容接收 vector 不会破坏业务数据。

提交任务后读回调继续切剩余帧，并续挂 `read_next()`。业务不再阻挡本轮回调继续执行，但任务可能在 post 返回前就被另一条线程取走；不能把“post 不在调用栈内同步执行”误解成“它一定等当前读回调结束才开始”。

### 3. dispatch 在 I/O 线程准备跨线程捕获

新增的 private 成员函数 `Session::dispatch(protocol::Frame request)` 只由 I/O 线程调用。它先在 I/O 线程读取 `socket_.get_executor()` 得到 executor，再提交：

```cpp
boost::asio::post(logic_pool_,
    [self = shared_from_this(), request = std::move(request), executor,
     work = boost::asio::make_work_guard(executor)]() mutable {
        // 逻辑任务
    });
```

post 的目标是逻辑池，捕获中的 executor 却是网络 executor，二者用途不同。request 拥有业务输入；self 保证 Session 存活；executor 告诉结果应送回哪里；work 告诉网络 io_context 仍有尚未回来的工作。所有捕获初始化都在调用线程内完成，不是由逻辑线程执行 `shared_from_this()` 或访问 socket。

`mutable` 允许从捕获成员再次移动 self、响应与 work。它不表示加锁或线程安全，只允许这个任务修改自己持有的数据。

### 4. 逻辑线程只处理消息数据

逻辑任务记录自己的 `std::this_thread::get_id()`，然后调用未修改的 `business::dispatch_message(request)`。JSON 解析、ID 分发、错误码和响应上限检查完全复用单元 6。得到的 response 拥有独立 string。

在这段任务中不访问 `self->socket_`、`self->stopped_`、发送队列或 Server 集合。self 只用于所有权转交，因此主线程停止 Session 时，逻辑线程不会同时读取停止标志形成数据竞争。业务任务不会因为连接关闭而自动取消；结果回来后才决定是否丢弃。

线程编号作为普通值随响应一起返回，再由 I/O 线程打印 `logic_thread=...; io_thread=...`。没有让两个线程共同拼接 std::cout 日志，避免为观察线程又增加一套日志同步机制。

### 5. 第二次 post 将响应送回 I/O

逻辑任务执行：

```cpp
boost::asio::post(executor,
    [self = std::move(self), response = std::move(response),
     work = std::move(work), logic_thread]() mutable {
        if (self->stopped_) {
            // 记录丢弃后返回
            return;
        }
        self->send(response.id, response.body);
    });
```

这里把 self、response 和 guard 从外层任务移到返回任务。外层不再使用移走的成员，即使 I/O 线程马上执行返回任务，也不会再与外层竞争 Session 状态。请求 Frame 在逻辑任务结束时释放；响应 Frame 在 I/O 返回任务结束时释放；发送时 encode_frame 仍在返回前将字节复制进既有发送队列。

`stopped_` 判断现在位于 I/O 线程，读错误、写错误、协议错误和 Ctrl+C 的停止操作也在该线程。因此不需要把 stopped_ 改成 atomic，也不需要给发送队列上锁。已停止时仅记录丢弃并释放对象，不调用 send、不重新注册、不重复 remove_session。

发送队列仍由 `writing_` 和写完成回调推进。逻辑池只有一个工作线程，当前业务由同一个 I/O 线程按切帧顺序 post 到同一池，返回任务也由同一逻辑线程依次 post 回同一 I/O，当前版本和验收保持连续请求顺序；跨连接只按 I/O 实际提交顺序，不承诺客户端墙钟时间先后。以后增加业务线程、异步业务或其他任务来源时必须重新分析顺序，不能认为增加线程后仍然成立。

### 6. work guard 解决哪个退出问题

假设只剩一个逻辑任务在处理，此时按 Ctrl+C：监听器和 socket 都关闭，取消回调注销连接，网络 io_context 可能没有任何待完成操作。但逻辑线程还要把响应 post 回来。如果没有 guard，run 可能先返回，后来的返回任务就没有线程继续派发。

每个请求在 I/O 线程建立 `make_work_guard(executor)`，跟随逻辑任务再移入返回任务，形成连续的工作计数。不是“每个请求一个永久 guard”；正常响应入发送队列或停止响应被丢弃后，返回任务销毁，guard 自动释放。已有 socket 操作或其他任务各自继续维持工作，最后一个任务结束且网络也收尾后 run 才能自然返回。

guard 只维持执行器的未完成工作计数，不拥有 io_context 本体，也不执行任务或等待线程，io_context 的对象寿命仍由 main 保证。self 管 Session，guard 管 run 是否可以因无工作而返回，两者不能相互替代。

### 7. Ctrl+C 先停止网络，最后 join

信号回调仍执行 `server.stop()`：关闭监听，给每条 Session 标记 stopped、关闭 socket 并清空待发帧。唯一 I/O 线程依次处理取消回调，读回调负责从集合注销。停止后不再续读，也不再提交新的业务任务。

已经排队或执行的逻辑任务仍完成计算，返回任务通过 stopped 判断丢弃结果。网络 run 等所有往返 guard、读写与 accept 回调收尾后自然返回；main 随后执行 `logic_pool.join()`，等待唯一工作线程结束，再打印 `Logic thread joined.` 与 `ChatServer stopped.`。

不在信号或读回调里 join，否则 I/O 线程会被阻塞，不能继续执行返回任务。也不调用 io_context.stop 或 logic_pool.stop 去跳过任务。本轮关闭是“立即停连接，已接收业务完成后丢弃响应并回收”，不是“等待所有回复送达客户端”的优雅排空。

Session 在 Server 注销后还可由逻辑任务保活，直到 I/O 返回任务丢弃响应才析构。main 的 Server 在正常流程一直活到任务全部收尾，不会把悬空 Server 引用交给后来的读回调。

## 有意保留的边界

逻辑池没有队列容量上限、业务超时或取消机制。一个慢任务让后面的所有业务排队，但不会占用 I/O 执行线程。关闭连接后，已提交任务仍会计算，停止要等待已有工作返回；真正无限阻塞的业务会导致退出等待，之后接入 RPC 或数据库时需处理超时，不能把本单元说成已经解决。

当前业务输入错误由既有 JSON catch 转成响应，没有新增层层 catch。异常不会自动跨线程传播到 main：Boost 1.91.0 thread_pool 的工作线程会对逃逸的未处理异常调用 std::terminate。本轮没有新增通用异常传递机制，也没有实测工作线程异常退出；这是后续业务扩展时须重新判断的边界，不把 main 的 catch 说成能够捕获工作线程异常。

本单元建立并发交接，不承诺业务吞吐或延迟改善。JSON 回显很短，任务投递与保活也有开销；慢任务验证只证明网络回调可继续执行，不证明第二个业务已并行完成。发送缓冲区、未排空停止、未认证消息和业务契约限制沿用单元 6。

## 本轮实际验证

本机 Visual Studio 18 2026、x64、MSVC 19.50.35730.0，构建产物仍在 .work。正常构建执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
python -B .work/stage04-unit07/contract.py
```

构建通过。contract.py 复制单元 6 的有界 TCP 验收，保存在新目录，未覆盖旧日志：24 个响应全部正确，连续消息与 7 类业务错误后的继续请求、UTF-8 与响应长度上限均通过；2 条 Session 的创建、注销、析构各 2 次，Ctrl+C 退出码 0，端口关闭。24 条回包日志显示一个稳定逻辑线程编号和一个稳定 I/O 线程编号，两者不同。

为了确定性验证“业务尚未完成”，临时脚本复制本轮 Session.cpp 到 `.work/stage04-unit07/slow/`，仅在调用 dispatch_message 前增加由文件释放的暂停点。暂停任务依然使用普通 2001 JSON 请求，不修改协议或提交版本，不增加测试消息 ID。临时等待超过 12 秒会终止验证进程，防止脚本失败后无限挂起。

临时 CMake 把目标的 Session.cpp 替换为这份副本，其余源码仍引用本轮项目文件，使用相同 MSVC 生成器，不污染常规构建：

```powershell
python -B .work/stage04-unit07/prepare_slow.py
cmake -S .work/stage04-unit07/slow -B .work/build/ChatServerUnit07-slow-msvc -G "Visual Studio 18 2026" -A x64
cmake --build .work/build/ChatServerUnit07-slow-msvc --config Release --target ChatServer --parallel 4
python -B .work/stage04-unit07/lifecycle.py
```

这组命令均实际执行成功，2 个生命周期场景均通过：

| 场景 | 实际观察 |
| --- | --- |
| 第一条业务暂停，第二条连接请求 | 释放暂停前，第二条连接已接受、读取、切帧并记录 Logic submitted；两边均无响应，说明 I/O 未阻塞而业务仍串行排队 |
| 暂停期间第一条连接结束发送 | 第一条连接已注销但未析构；释放任务后响应被丢弃，才析构，第二条连接收到正确响应并能继续请求 |
| 业务执行中按 Ctrl+C | 暂停任务和其后排队任务共 2 条；监听与两连接先关闭、注销，进程仍存活且未 join；释放后 2 条响应均丢弃、Session 析构，再 join，退出码 0 |

断连场景的线程日志为 logic_thread=40368、io_thread=17208；编号仅用于说明当次确实不同，不是固定配置。正常验证及两个生命周期进程各创建、注销、析构 2 条 Session，没有重复注销；两个生命周期场景错误日志均为空，关闭中的任务没有发起新写。

脚本和证据分别在 `.work/stage04-unit07/result.json`、`lifecycle-result.json`、`server.out.log`、`disconnect.out.log` 和 `shutdown.out.log`，不提交到源码库。正常构建验证和临时慢任务构建明确区分；未运行协议 CTest、Qt、GateServer、Redis/gRPC、压力或性能测试。测试没有触发未知异常，也没有覆盖未来多线程 I/O 的状态同步。

## 阅读与验收

按 `main.cpp → Server 构造与 accept → Session::handle_read → dispatch 的第 1 次 post → dispatch_message → 第 2 次 post → send → main 的 join` 阅读。封包继续使用单元 6 的请求和响应，启动命令仍是 `.work/build/ChatServerProtocol-msvc/Release/ChatServer.exe 14514`；看到响应日志中逻辑线程与 I/O 线程编号不同即可对应本轮路径。

请能复述两个问题：为什么逻辑线程持有 self 却不能直接读 stopped；为什么 socket 已经全关了，run 仍须等业务返回。前者靠“对象存活”和“状态访问线程”分开理解，后者靠“Session 所有权”和“executor 工作计数”分开理解。本单元完成后停下等用户验收，不自动引入 strand 或多线程 I/O。
