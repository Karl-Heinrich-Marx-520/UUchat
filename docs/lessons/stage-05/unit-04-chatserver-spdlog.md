# 阶段五单元 4：用 spdlog 记录 ChatServer 运行过程

日期：2026 年 11 月 7 日。

本单元把 ChatServer 分散在 `std::cout` 和 `std::cerr` 的输出统一为 spdlog 日志。目标是让多个 I/O worker 和逻辑 worker 输出完整、带等级和线程号的记录，并让高频网络细节默认不再刷屏；不改变 TCP、业务处理、Session 状态或线程模型。

## 1. 日志在当前结构里的位置

ChatServer 有 2 个 I/O worker 和 1 个逻辑 worker。不同 Session 的回调可以并行执行，因此逐段 `std::cout << ...` 输出不保证整条记录作为一个整体写入；`Session` 的 strand 只串行化同一个 Session 的回调，不会把不同连接的输出合并成完整日志行。

本单元在 `main()` 中设置 spdlog 的默认 logger，其他源文件直接使用同一个 logger。默认 logger 使用同步多线程控制台 sink；logger 负责串行化日志输出，strand 仍只负责 Session 状态，两者解决的问题不同。没有加入异步日志队列或自建日志封装。

## 2. 从进程启动读起

`server/ChatServer/src/main.cpp` 在建立线程池之前设置格式与等级：

```cpp
spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [thread %t] %v");
spdlog::set_level(spdlog::level::info);
```

每条记录因此带有时间、等级、线程号和正文。默认等级为 `info`：`info`、`warn`、`error` 和 `critical` 会显示，`debug` 不会显示。开发者需要观察逐次收发时，可以在启动代码把等级调为 `debug`，Session 的读字节、解帧、队列和写回调记录便会出现。

线程号来自当前写日志的线程。逻辑处理结果回到 Session strand 后，日志前缀显示执行回调的 I/O worker；异步业务本身仍在逻辑 worker 上运行。日志格式只帮助识别执行位置，不证明多个事件之间存在额外同步关系。

## 3. 按执行路径和重要性记录

`server/ChatServer/src/Server.cpp` 保留连接建立和会话登记的 `info` 记录。Session 注销数量属于调试信息，改为 `debug`。这样默认输出可以回答“哪个客户端连接、对应哪个 Session、当前登记多少会话”，而不会把每次内部表操作都当成常规事件。

`server/ChatServer/src/Session.cpp` 的日志沿着异步路径分层：

1. 构造、析构和停止状态属于对象诊断，使用 `debug`。
2. 每次读到的字节、解出的帧、解码器残留、逻辑任务提交、响应排队和写回调使用 `debug`。它们有助于跟踪协议和队列，但频率随网络活动增长，不应默认逐条打印。
3. 完成认证并绑定 `user_id`、连接结束使用 `info`，保留连接生命周期和身份关联。
4. 非法协议帧使用 `warn`；非正常读写失败使用 `error`。对端正常 EOF 和主动停止仍按连接结束记录，不提升为错误。

日志保留 `session_id`、认证后的 `user_id` 和消息 ID，便于把 Server 接入、Session 处理及业务返回串起来。账号密码、Token 和消息正文不写入日志。

`server/ChatServer/src/AsioThreadPool.cpp` 的 worker 启动日志也使用统一 logger，所以两个 I/O 线程的记录采用相同格式。`main.cpp` 的正常退出步骤使用 `info`，最外层异常边界使用 `critical`；异常仍由 main 负责结束进程，没有在每个异步函数里重复捕获。

## 4. 构建依赖和运行观察

ChatServer CMake 从现有 vcpkg `x64-windows` 安装前缀查找 spdlog，并链接 `spdlog::spdlog_header_only`。header-only 目标避免新增 spdlog 运行时 DLL；格式化依赖仍由 vcpkg 包目标提供。当前构建环境安装的是 spdlog `1.17.0` 和 fmt `12.1.0`。

如果新环境尚未安装依赖，在 `D:/cppsoft/vcpkg` 执行：

```powershell
vcpkg install spdlog:x64-windows
```

随后用项目现有的 Visual Studio x64 生成目录构建：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
```

运行 ChatServer 并用客户端认证、回显后，默认可见启动、连接、认证、结束和退出记录。若要检查单次读写与队列顺序，可暂时将 `spdlog::set_level(spdlog::level::info)` 改为 `debug` 并重新构建；这只改变日志过滤，不改变服务行为。

## 5. 设计边界

本单元选择同步日志，因为当前重点是获得一致格式和等级，尚无测量结果说明控制台日志是瓶颈。异步 spdlog 会额外引入日志队列、工作线程、满队列策略和退出时的刷新顺序；这些都不是当前需要的服务端并发概念。

本机以 MSVC Visual Studio x64 构建 ChatServer 成功。运行时发送一条未认证的 `2001` 请求，服务返回 `2099 / 1005`；控制台显示带时间、等级和线程号的连接生命周期记录，默认 `info` 下未显示逐次收发的 `debug` 记录，Ctrl+C 后正常退出。未做认证流程、压力测试或日志性能对比，不据此声称吞吐提升。
