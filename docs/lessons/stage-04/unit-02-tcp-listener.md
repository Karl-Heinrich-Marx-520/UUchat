# 阶段 4 单元 2：TCP 监听与连接建立

日期：2026 年 10 月 25 日。分支：`stage/04-chatserver-protocol`。

单元 1 已由用户确认理解并验收。本单元只增加可启动的 ChatServer 监听入口，目标是看清一次连接从监听到接收、再到释放的执行顺序。当前版本接受连接后立即关闭，不处理消息，也还不是聊天长连接服务器。

## 开始前核对的实际状态

本轮读取了根目录 `AGENTS.md`、阶段三出口 `docs/handoff/stage-03-redis-grpc-exit.md`、单元 1 文档及当前协议代码；开始时工作区干净，分支为 `stage/04-chatserver-protocol`。已有 `ChatProtocol` 静态库和 `ChatProtocolTest`，没有 ChatServer 可执行目标、TCP 监听器或 Session。阶段三实际验证码链路已使用 Redis 和 gRPC，规则中的早期内存存储描述不代表当前实现。

本机 GateServer 构建缓存使用 `Visual Studio 18 2026`，Boost 头文件路径为 `D:/cppsoft/boost_1_91_0/boost_1_91_0`。本单元继续使用这组配置和 MSVC；Qt 客户端工程、GateServer、验证码服务及单元 1 的协议实现均未改动。

本轮对照了 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md` 的服务器章节，以及 `参考/llfcchat/开发文档/day16-asio实现tcp服务器.md`。借鉴的是持续 accept 的执行顺序；笔记中的 Session 表、多线程和 strand 尚不属于本单元。

## 先理解三个对象

`io_context` 负责派发异步完成回调。本次只有主线程调用 `run()`，也只有这一线程读写监听器状态，因此暂时不需要 strand、锁或线程池。登记异步操作与运行回调是两件事：调用 `async_accept` 会发起等待，完成回调随后由 `run()` 派发。

`tcp::acceptor` 是监听 socket，负责等待新连接；`tcp::socket` 是接收成功后代表一条已连接通道的对象，两者职责不同。监听器继续存在时，可以不断产生新的连接 socket。

`main` 在栈上依次创建 `io_context`、`Server`、`signal_set`，并在这些对象都存在期间调用 `run()`。`Server` 持有 `acceptor_`，accept 回调按值接收新 socket；回调返回时，该 socket 析构并关闭连接。`[this]` 和 `[&server]` 都不拥有对象，它们之所以可用，是因为这些对象的作用域覆盖了回调执行期间，不能把这组捕获原样搬到会提前销毁 Server 的程序里。异常路径会直接退出 `run()` 并展开这些局部对象，随后不再运行这个事件循环。

```text
main
  ├─ io_context：单线程执行 run()
  ├─ Server
  │    └─ acceptor_：始终等待下一条连接
  │         └─ accept 回调的 socket：回调返回时关闭
  └─ signal_set：收到 Ctrl+C 后调用 Server::stop()
```

## 顺着代码走一遍

### 1. main 解析端口并构造监听器

`server/ChatServer/src/main.cpp` 默认使用端口 `14514`，也接受一个十进制端口参数。`std::from_chars` 把字符解析为整数；只有完整解析且结果在 `1` 到 `65535` 之间，才转换为 `unsigned short`，避免将 `65536` 截断成 `0`，也避免把 `14514abc` 当成合法端口。解析错误与启动错误统一交给 `main` 的一个 `catch`，输出 `Fatal:` 并以失败码退出。本轮未单独测试非法命令行输入，不把代码检查当成运行验证。

随后创建 `io_context` 和 `Server server(io_context, port)`。`Server.cpp` 的初始化列表用 `tcp::endpoint(address_v4::loopback(), port)` 指定 `127.0.0.1` 和端口，因此只接受本机连接；构造 `acceptor_` 时完成打开监听 socket、绑定地址及监听。第三个参数 `false` 禁止构造函数默认设置地址复用，本单元要求第二个监听实例在端口已占用时明确失败。

### 2. start 登记第一轮 accept

`server.start()` 只调用 `accept_next()`，由后者调用 `acceptor_.async_accept(...)`。此时程序还没进入 `run()`，因此不会在 `start()` 的函数栈内直接执行完成回调。构造函数只建立监听资源，`start()` 单独发起异步等待，方便区分对象初始化和异步流程启动。`start()` 的约定是只调用 1 次，保持任一时刻只有一个待完成的 accept。

`Server.h` 只保留 `acceptor_` 一个成员。没有 Session 表、用户 ID、发送队列或协议解析成员；本轮也不把 `ChatProtocol` 链接到 ChatServer，因为还没有调用它的收发路径。

### 3. run 派发接收完成回调

`io_context.run()` 在主线程等待并执行完成回调。客户端连入后，Asio 把操作结果和新建的 `tcp::socket` 传给 accept 回调。回调按下面的顺序执行：

1. 先检查 `acceptor_.is_open()`。如果退出流程已关闭监听器，就直接返回，不再发起 accept；即使接收成功的结果在停止前已经排队，这个判断也避免往已关闭的监听器续挂操作，该回调得到的 socket 仍会析构释放。
2. 监听器仍开着却收到错误时，抛出 `boost::system::system_error`。当前没有错误恢复需求，异常直接从回调传出 `run()`，由 `main` 记录并结束程序；没有无条件重试循环，也没有每层重复捕获。这里沿用 Asio 的 `boost::system` 错误类型，而不是强行改成 `std::error_code`。
3. 成功时输出远端地址，再调用 `accept_next()` 登记下一轮等待。该调用登记的是异步操作，并不在本回调内递归处理下一条连接，所以持续 accept 不会让调用栈越积越深。

最后回调返回，按值接收的 `socket` 析构，客户端读取到 EOF。在本单元不发送数据的前提下，EOF 是服务端主动释放连接的可观察结果。日志中的 `closing after accept (unit 02)` 明确提示这一临时行为，不能把连接成功理解为已经具备聊天收发能力。

### 4. Ctrl+C 结束监听

`signal_set` 异步等待 `SIGINT`、`SIGTERM`；收到信号后，其回调与 accept 回调都由同一个 `run()` 线程执行。信号回调调用 `server.stop()`，`stop()` 关闭 `acceptor_`，等待中的 accept 随后以取消结果收尾。accept 回调发现监听器已关闭就返回，不再登记下一轮等待。

信号等待本身只登记了一次，退出时不再续挂；最后一个 accept 回调完成后，没有待完成的工作，`run()` 自然返回，输出 `ChatServer stopped.`。因此本轮不需要 `io_context.stop()` 或 `work_guard`。这只覆盖监听器退出，不能当作已实现未来长连接、发送队列或业务任务的排空退出。

## CMake 改了什么

`server/ChatServer/CMakeLists.txt` 将 CMake 工程名从 `ChatServerProtocol` 改为 `ChatServer`，新增 `ChatServer` 可执行目标，编译 `Server.cpp` 和 `main.cpp`。单元 1 的 `ChatProtocol`、`ChatProtocolTest` 目标名称与实现保持不变。工程名和构建目录名称是两件事，所以继续复用 `.work/build/ChatServerProtocol-msvc/` 不影响生成服务器目标。

新增目标按 GateServer 的约定使用 Boost 头文件、Windows socket 库 `ws2_32`/`mswsock`、`/utf-8` 和相同的 `_WIN32_WINNT` 设置。配置时检查 `MSVC`，防止再次误用 MinGW；这条限制只作用于 ChatServer 子工程，不改 Qt Kit。

## 本轮实际验证

2026 年 10 月 25 日，使用 Visual Studio 18、x64、MSVC `19.50.35730.0`、Windows SDK `10.0.26100.0`，执行以下命令并完成 Release 构建：

```powershell
cmake -S server/ChatServer -B .work/build/ChatServerProtocol-msvc -G "Visual Studio 18 2026" -A x64
cmake --build .work/build/ChatServerProtocol-msvc --config Release --parallel 4
```

验收启动 `.work/build/ChatServerProtocol-msvc/Release/ChatServer.exe 14514`，使用本机 TCP 测试连接验证，不依赖 Qt 界面或阶段三的 Redis/gRPC 服务。结果如下：

| 场景 | 本轮观察结果 |
| --- | --- |
| 启动 | 日志显示监听 `127.0.0.1:14514` |
| 连续连接 2 次 | 服务端记录 2 条接收日志，每次客户端读取均得到 EOF，监听器继续运行 |
| 第 2 个实例监听相同端口 | 输出 `Fatal: bind:`，错误码为 `10048`，退出码为 `1` |
| 向服务器控制台发送 Ctrl+C | 输出 `ChatServer stopped.`，退出码为 `0` |
| 退出后连接原端口 | 无法连接，端口不再监听 |
| 正常验收进程的标准错误 | 空 |

第一次验收发现 Asio 的 endpoint 构造函数默认启用地址复用，两个实例在本机 Windows 上都可能绑定成功，端口占用检查因第二个实例没有退出而超时。核对本机 Boost 头文件后，给构造函数传入 `false`，关闭默认复用，再重新构建并通过上述验收。两个临时进程均已清理，不把第一次超时记录成通过。

临时验收脚本、服务日志和 JSON 结果位于 `.work/stage04-unit02/`，不提交到源码库。协议源码未改，本轮不重复单元 1 的全部协议测试；原有测试目标成功构建不等于本轮重新验证协议行为。

## 你如何验收和复述

在项目根目录打开一个 PowerShell，执行：

```powershell
& ./.work/build/ChatServerProtocol-msvc/Release/ChatServer.exe 14514
```

在另一个 PowerShell 中执行两次以下代码。每次 `$received` 应为 `0`，代表读取到 EOF；服务端应打印两条接收日志。`ReceiveTimeout` 只是防止手工验收无限等待。

```powershell
$tcp = [System.Net.Sockets.TcpClient]::new()
try {
    $tcp.Connect('127.0.0.1', 14514)
    $tcp.ReceiveTimeout = 3000
    $buffer = [byte[]]::new(1)
    $received = $tcp.GetStream().Read($buffer, 0, 1)
    $received
} finally {
    $tcp.Dispose()
}
```

回到服务端窗口按 Ctrl+C，应看到正常停止日志。复述时抓住这条主线：`main` 管理作用域和事件循环，`Server` 管理监听器；`async_accept` 登记等待，`run()` 派发回调；接收后续挂下一轮，当前 socket 析构关闭；信号关闭监听器，取消回调完成后 `run()` 自然返回。

本单元完成后停下等待用户验收。下一单元再讨论由 Session 接管 socket、保持连接并读取字节，本轮不提前实现。
