# 阶段 4 单元 3：Session 接管连接与异步读取生命周期

日期：2026 年 10 月 25 日。分支：`stage/04-chatserver-protocol`。

单元 2 已由用户验收。本单元把“接收后立即关闭”的 TCP 连接交给独立 Session，让一条连接能够保持并反复读取字节，重点理解 socket 所有权、缓冲区生命周期、读回调保活及注销后的析构。

## 开始时的实际问题和本次边界

本轮重新读取根目录 `AGENTS.md`、阶段三出口、单元 2 文档、ChatServer 实际源码和 MSVC 构建配置。开始时工作区干净，HEAD 为 `9735c90`。单元 2 已有单线程监听器，accept 回调按值接收 socket，却没有把它交给任何长期存活的对象；回调结束时 socket 析构，所以客户端马上得到 EOF。这是旧单元有意保留的教学行为，本单元需要改变的就是这一点。

新版本仍使用单线程 `io_context`、本机地址 `127.0.0.1` 和默认端口 `14514`。新增 `Session`、持续读循环及用于统一停止的会话集合。ILV 编解码库保持原样，本次不调用它；收到的字节只计数，随后复用缓冲区，不解析 JSON、不回包、不转发。Qt 客户端、GateServer、Redis 和 gRPC 均不在本次改动范围内。

参考依据是 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md` 中 Session 的读缓冲区和 `shared_from_this()` 保活方式。本次没有继承其中的单例、线程池、strand、UUID、消息节点和逻辑线程结构。Asio 的缓冲区有效期要求也核对了本机 Boost 1.91.0 的 `basic_stream_socket.hpp`：调用者仍拥有底层内存，必须让它保持有效直到完成回调被调用。

验收条件是：连接建立后不立即关闭，同一连接能先后收到多次输入；第一条连接存在时还能接收另一条连接；客户端正常结束发送后会话注销并析构；有活动连接时按 Ctrl+C，服务器关闭全部 socket、处理收尾回调并退出，监听端口释放。

## 先看对象关系

```text
main 的作用域
  ├─ io_context：只有主线程调用 run()
  ├─ Server
  │    ├─ acceptor_：等待新连接
  │    └─ sessions_：强持有各个 Session
  │         └─ Session
  │              ├─ socket_：独占一条已连接 socket
  │              ├─ read_buffer_：1024 字节读缓冲区
  │              ├─ peer_：关闭前缓存的远端地址
  │              ├─ received_bytes_：本连接累计字节数
  │              └─ server_：非拥有引用，供读回调注销自己
  └─ signal_set：触发 Server::stop()

待完成的 read 操作
  └─ 完成回调捕获 self（shared_ptr<Session>），额外保活上述 Session
```

`Server` 仍是 `main` 的栈对象，不是 `shared_ptr`。每条 Session 由 `std::make_shared` 创建，`Server::sessions_` 强持有它，Session 只保存 `Server&`，不拥有服务器。这里没有反向的强所有权环，因此也不需要为了套用参考代码而把 Server 改成 `shared_ptr` 再给 Session 一个 `weak_ptr`。

`Server&` 有明确前提：Server 必须活到所有会话回调结束。正常路径由 `main` 保证：先调用 `run()`，全部 accept 和 read 收尾后 `run()` 返回，随后才销毁 Server。异常路径中程序会退出 `run()` 并展开局部对象，不再运行这个事件循环；之后 `io_context` 释放尚存的回调，Session 析构不访问 `server_`。如果以后允许提前销毁 Server、另一个线程运行事件循环或重新调用 `run()`，就必须重新检查此处的引用约定。

## 按执行顺序读代码

### 1. accept 回调把 socket 移交给 Session

改动位置是 `server/ChatServer/src/Server.cpp` 的 `accept_next()`。原来打印连接后直接续挂 accept；现在成功分支先执行：

```cpp
auto session = std::make_shared<Session>(std::move(socket), *this);
sessions_.insert(session);
session->start();
accept_next();
```

`std::move(socket)` 把连接资源移交给 Session 构造过程。构造函数再把参数移入 `socket_` 成员，accept 回调中的旧 socket 不再负责这条连接，回调返回不会关闭 Session 拿到的 socket。`*this` 是 Server 本身，Session 保存对它的引用以便结束时注销。

先 `make_shared`，再登记到 `sessions_`，最后 `start()`。这个顺序使启动异步读取时，共享所有权已经建立，而且 Server 已经能在退出时找到这条连接。随后 `accept_next()` 等待新客户端，Session 自己的读操作则等待当前连接的数据；两个操作可以同时处于等待状态，但本轮完成回调仍由单个线程依次执行。

`Server.h` 新增 `std::set<std::shared_ptr<Session>> sessions_`，只为了保存活动会话、注销及退出时遍历，不引入用户 ID 或 UUID 查找。此时集合是连接资源管理工具，不是登录用户表。

### 2. Session 构造并保存读状态

新文件 `server/ChatServer/include/Session.h` 声明类，`src/Session.cpp` 实现。Session 构造函数按成员声明顺序初始化 `socket_`、`server_`、`peer_`；先接管连接，再从已初始化的 socket 取远端地址。缓存 `peer_` 后，连接关闭甚至析构日志都不必重新查询一个已关闭的 socket。

`read_buffer_` 是成员数组，随 Session 存活；`received_bytes_` 从 `0` 开始，只用于观察多次读取。这里的 `1024` 是单次读取可使用的缓冲区容量，与 ILV 的消息体上限是两个概念。一次读取不必填满数组，也不代表完整业务消息；未来一条消息可能需要多次读取，一次读取也可能包含多条消息。

构造函数打印 `Session created`；析构函数打印 `Session destroyed`，用于本单元直接观察生命周期。析构日志之后成员才按顺序自动析构；通常在此之前，结束路径已经调用 `stop()` 关闭 socket。没有手动释放缓冲区或释放 `this`。

### 3. start 和 read_next 建立读回调保活链

`Session::start()` 只调用 `read_next()`，并约定只调用 1 次。`read_next()` 的关键代码是：

```cpp
socket_.async_read_some(
    boost::asio::buffer(read_buffer_),
    [self = shared_from_this()](const boost::system::error_code& error, std::size_t bytes) {
        self->handle_read(error, bytes);
    });
```

`boost::asio::buffer` 只是描述内存地址和长度，不复制数组，也不拥有数组。若它引用函数内临时数组，函数返回后异步操作仍可能写入失效内存。本次把数组放进 Session，再让回调捕获 `shared_ptr`，同时保证 socket 和数组存活。

`enable_shared_from_this<Session>` 允许对象获得指向自身的共享指针，但不会自行创建正确的拥有关系。只有先由 `make_shared` 管理对象，`shared_from_this()` 才可用；因此构造函数不发起读取，而是在构造和登记完成后调用 `start()`。

回调里的 `self` 是按值保存的共享指针。即使 `accept_next()` 中的局部 `session` 变量已经离开作用域，集合与待完成回调仍持有 Session。Session 没有把回调对象作为成员保存，正常运行中也能通过结束读取打断这条保活链。

### 4. handle_read 消费本批字节并继续等待

读操作完成后，回调调用 `self->handle_read(error, bytes)`。`bytes` 是本次实际有效字节数，数组后面的旧字节不属于本轮输入。当前仅把 `bytes` 加入 `received_bytes_` 并打印日志，暂时不保存或解释收到的内容；成功分支随后调用 `read_next()`，把同一个成员数组用于下一次读取。下一单元接入协议时，必须先把有效的前 `bytes` 字节交给解码器，再复用这个数组。

下一次读只能在上一次完成后发起，因此每条 Session 同时只有一个挂起读取，不会有两个操作同时写这块数组。新的读回调在当前回调返回前已经捕获新的 `self`，所以当前回调释放自身的引用后，Session 仍能等到下一批输入。

代码先统计非零的 `bytes`，再处理错误，避免把“带有效字节的终止结果”直接忽略。没有续挂读取时，保活链就在当前回调结束后停止。

### 5. EOF、读错误和主动停止如何结束会话

`handle_read()` 的第二步检查 `error || !socket_.is_open()`。EOF 表示对端正常结束发送，其他读错误也会结束该 Session；如果 Server 已经关闭 socket，就归类为服务器主动停止。主动关闭时也可能已有成功读结果在等待派发，所以不能只依赖错误码，还要检查 socket 是否已经关闭，防止关闭后又发起下一次读取。

终止分支按下面顺序执行：

```cpp
stop();
server_.remove_session(shared_from_this());
return;
```

`stop()` 关闭 socket，不直接从集合删除。`Server::remove_session()` 调用 `sessions_.erase(session)`，移除的是集合中的共享指针，不是直接销毁对象。当前读回调仍持有 `self`，因此 `handle_read()` 的后半段可以安全执行；回调返回并释放最后的拥有者后才进入 Session 析构函数。日志顺序应是 `Session ended`、`Session removed`、`Session destroyed`。

EOF、`operation_aborted` 和已知的主动停止不作为异常故障写入标准错误；连接仍开着时收到其他读错误会记录 `Read failed`，随后也关闭并注销。这是终止一条连接的边界，不把普通网络断开抛给 `main` 杀掉整台服务器，也不添加多层 `catch`。

### 6. Ctrl+C 时关闭整个会话集合

单元 2 的 `Server::stop()` 只关闭监听器；现在还遍历 `sessions_`，对每个 Session 调用 `stop()`。如果仅停监听，不关活动 socket，挂起读取会让 `run()` 继续等待，服务器无法结束。

遍历期间 Session 只关闭 socket，不同步注销。由于本轮只有一个线程执行 `run()`，读完成回调要等本次停止流程返回后才派发，因此不会一边遍历集合一边删除元素。每个结束回调再各自注销，集合最终清空；最后一个异步操作收尾后 `run()` 自然返回。

这不是完整的优雅关闭：当前直接 `close`，没有显式 `shutdown`、输出排空或发送队列；本轮 Windows 对仍有挂起接收的活动连接让对端观察到连接重置。因此本单元要求资源释放、退出码正确，不承诺服务器停止时所有客户端只能收到 EOF。读回调通过 `socket_.is_open()` 识别主动停止，避免将本轮观察到的本机主动中止错误误报为未知连接故障。

## 其他改动与未改动的部分

`main.cpp` 更新启动提示，改为持久 Session 与字节读取，并补充退出注释；信号流程仍是调用 `server.stop()`，没有增加 `io_context.stop()`、锁或后台线程。CMake 只给 ChatServer 目标加入 `Session.h`、`Session.cpp`，继续使用 Visual Studio 18 x64 和 MSVC。

`MessageProtocol` 和其测试未改动，ChatServer 本轮仍不链接协议库。读出的字节目前被消费后丢弃，客户端等待服务端回复会一直等到超时或连接关闭，这是本单元的预期行为。Qt TCP 管理类、鉴权和消息路由都尚未实现。

## 本轮实际验证

2026 年 10 月 25 日实际执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --parallel 4
python .work/stage04-unit03/smoke.py
```

CMake 因目标源文件列表变化自动重新配置，随后 MSVC `19.50.35730.0` 完成 Release 构建。验证脚本只存在于 `.work/`，使用真实 TCP 客户端与隐藏控制台服务器，不依赖 Redis、gRPC 或 Qt。

| 验收场景 | 本轮实际结果 |
| --- | --- |
| 建立连接后不发送数据 | 观察窗口 0.25 秒内无回复、无 EOF，连接保持 |
| 第一条连接发送两批字节 | 先发 `hello`，观察到累计 `5` 后再发 ` world`，累计变为 `11` |
| 第二条连接连入 | 在第一条连接仍存在时成功接入，发送 `peer-b`，独立累计为 `6`，两条连接均保持 |
| 第一条连接结束发送 | 客户端执行写方向 shutdown，收到 EOF；服务端会话注销，活动数从 `2` 到 `1`，该 Session 析构 |
| 第二条连接仍活动时 Ctrl+C | 客户端观察到连接重置；服务端记录 `reason=server stopped`，活动数变为 `0`，第二条 Session 析构 |
| 进程与资源收尾 | 退出码 `0`，打印 `ChatServer stopped.`，共创建 `2` 条 Session、析构 `2` 条，原端口不再接受连接 |
| 正常完成这轮验收的标准错误 | 空 |

验收脚本先等待第一批的日志才发送第二批，以证明读回调确实能续挂，不据此推断 TCP 总会保留发送边界。空闲检查只证明该短暂观察窗口内连接未被立即关闭，不代表已经实现心跳、空闲超时或无限期网络存活保证。

首次验收把服务器停止后的客户端结果限定为 EOF，实际 Windows 返回连接重置 `10054`，因此该次脚本失败。核对日志后确认会话均注销、析构，服务器正常退出；随后将验收调整为允许 EOF 或连接重置，并将主动停止的服务端日志与连接仍开着时的读错误区分，重新构建后得到上述通过结果。未添加优雅关闭实现来扩大本单元范围。

临时脚本、JSON 结果和服务日志存放在 `.work/stage04-unit03/`，不属于提交文件。协议实现未改动，本轮不重复协议测试，也不把构建成功当作协议测试重新通过。

## 手工验收与复述

在项目根目录启动：

```powershell
& ./.work/build/ChatServerProtocol-msvc/Release/ChatServer.exe 14514
```

在另一终端执行下面代码。此版本不回包，因此不要套用单元 2 的阻塞读取 EOF 验收方法；保留 `$tcp` 并观察服务端的累计字节日志。

```powershell
$tcp = [System.Net.Sockets.TcpClient]::new()
$tcp.Connect('127.0.0.1', 14514)
$stream = $tcp.GetStream()
$first = [System.Text.Encoding]::UTF8.GetBytes('hello')
$stream.Write($first, 0, $first.Length)
# 看到累计 5 后，再在同一个终端执行下一次 Write。
$second = [System.Text.Encoding]::UTF8.GetBytes(' world')
$stream.Write($second, 0, $second.Length)
```

确认累计到 `11` 后，可在客户端执行 `$tcp.Dispose()` 观察注销和析构，或保留连接并在服务端按 Ctrl+C 观察统一停止；最后释放客户端对象。服务端每次读到的块大小可以不同，验收累计字节而不是回调次数。

请顺着这条流程复述：accept 把 socket 移交给 Session；集合负责管理连接，读回调的 `self` 保证对象和缓冲区有效；成功读完就续挂下一次；结束时先关闭再注销，最后一个回调释放后析构；退出时 Server 关闭全部连接，读回调逐一收尾，事件循环自然返回。

本单元到此结束，等待用户验收后再接入 ILV 增量解码与帧边界验证，不自动开始下一单元。
