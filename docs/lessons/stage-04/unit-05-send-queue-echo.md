# 阶段 4 单元 5：发送队列与 ILV 回包

日期：2026 年 10 月 25 日。分支：`stage/04-chatserver-protocol`。

本单元由用户明确要求开始。目标是给当前 Session 加入串行发送队列，把收到的合法 ILV 帧按原 ID、原消息体回显，让客户端能够实际核验完整回包；不扩展登录、Token、消息路由或双客户端聊天。

## 开始前的实际状态

本轮读取了项目 `AGENTS.md`、阶段三出口、单元 4 尾部接收补充记录、Session、Server、MessageProtocol 和 CMake。开始时工作区干净，HEAD 为 `9b6f2c4`。服务器能够以 `prepare → async_read_some → commit → try_pop` 直接接收并切帧，但只打印帧元数据，不调用写操作。客户端等待回包会一直等待。

本轮对照了 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md` 中 `Send/StartWrite` 的思路，特别是“在途数据交给写回调持有”和“先构造 buffer 再移动所有权”。参考代码的逻辑线程、互斥锁、strand 和单例都不属于当前单线程回显路径，不照搬。

同时核对了本机 Boost 1.91.0 的 `boost/asio/write.hpp`，以及官方文档 <https://www.boost.org/doc/libs/1_91_0/doc/html/boost_asio/reference/async_write/overload1.html>：`async_write` 会持续写完给定数据或遇到错误，完成前不能在同一 stream 上发起另一个写操作，底层发送内存必须持续有效到完成回调。

验收是分片输入到齐后准确回显、多帧回复有序、队列空闲后还能继续回包，以及读写期间结束连接时缓冲区与 Session 正确释放。构建继续使用 Visual Studio 18 x64 和 MSVC。

## 先区分三种状态

`Session.h` 新增 `send_queue_`、`writing_` 和 `stopped_`：队列保存尚未开始发送的完整帧；`writing_` 表示已有一个写操作尚未回调；`stopped_` 表示此会话已经开始终止，禁止继续收发。

```text
Session
  ├─ decoder_：独立拥有接收内存及半帧
  ├─ send_queue_：拥有等待发送的 vector<char>
  ├─ writing_：最多一个写操作在途
  └─ stopped_：停止后不再启动读写

在途写回调
  ├─ self：shared_ptr，保证 Session 存活
  └─ frame：unique_ptr<vector<char>>，独占正在发送的帧
```

队列只包含“待发”，不包含“正在发送”。因此队列可能已空，但 `writing_` 仍为真；如果仅看队列是否为空就启动写操作，会与当前在途写重叠。反过来，读回调执行完毕也不代表写已完成，完成状态只能由写回调更新。

所有状态仍只在单线程 `io_context::run()` 中访问，读、写完成回调依次执行。一个读和一个写可以同时等待，它们使用不同内存；同一连接的两个写则不能重叠。本轮不需要 strand 或 mutex，因为没有跨线程调用发送入口。

## 顺着一条消息的路径阅读

### 1. handle_read 完成切帧后发起回显

`Session.cpp` 保留第一句 `decoder_.commit(bytes)`，即使停止后的取消回调收到 0 字节，也先提交以恢复接收区有效长度。只有 `bytes > 0 && !stopped_` 才消费本批输入，避免停止后已有成功读结果排队却又生成回复。

每次 `try_pop()` 返回完整帧后，新增 `send(frame->id, frame->body)`。这里没有解析 JSON，也没有依据业务 ID 分发处理；只把完整消息作为二进制 body 回显。因此 `65535` 等合法非 0 ID 仍只是协议测试字段，不代表业务或鉴权已经接受它。

### 2. send 编码并进入待发队列

新增的 `send()` 是 private，只从本 Session 的读回调调用。它执行 `send_queue_.push(protocol::encode_frame(id, body))`，把完整 ILV 帧保存为独立的 `vector<char>`。`encode_frame` 复制消息体到发送内存，所以读回调随后继续销毁临时 Frame、取下一个帧或扩展接收 vector，都不会影响已经排队的回复。

如果 `writing_` 为假，则调用 `write_next()`；否则只排队，等当前写完成来续发。输出的 `Queued echo` 日志中的 `waiting` 包括刚入队但可能马上取出的帧，不是活动连接数，也不是“待发加在途”的总数。

### 3. write_next 将一帧交给写回调

`write_next()` 通过 Debug 断言要求此刻没有在途写，队列为空就返回。非空时依次执行：

```cpp
auto frame = std::make_unique<std::vector<char>>(std::move(send_queue_.front()));
send_queue_.pop();
const auto payload = boost::asio::buffer(*frame);
writing_ = true;
```

先把队头 vector 的内容移动到独立对象，再从队列删除原来的空对象。`unique_ptr` 表示这帧的唯一所有权，真正的字节数组仍由 vector 管理。这里的“出队”发生在启动写之前，后续安全性靠回调持有该帧，而不是靠队列保留队头。

必须先得到 `payload`，再在 `async_write` 的回调捕获中 `frame = std::move(frame)`。如果在同一次函数调用的两个参数中同时访问 frame 并移动它，不能依赖源码排列顺序保证先访问，可能先被移动而失去所有权。分成两条语句直接消除这个问题。

随后启动 `boost::asio::async_write(socket_, payload, callback)`，回调同时持有 `self` 和 frame。局部 payload 只是内存描述对象，函数返回不影响底层字节；Session 保活也不能代替 frame 保活，二者各自保证不同资源。

### 4. 写完成后才续发下一帧

写回调先把 `writing_` 清成假，并打印本次完成的 bytes 与帧总字节数，然后依次处理：

1. 如果会话已停止，直接返回，不再发送队列里的其他数据，也不重复注销。即使操作早已成功、成功结果只是在停止后才派发，也遵守同一规则。
2. 如果本次写出错，打印 `Write failed`，调用统一 `stop()` 后返回。失败时 bytes 可能小于整帧，不能当成完整回复，也不重试发送整个帧以免重复数据。
3. 正常写完才调用 `write_next()`，取下一帧继续；队列为空时写链自然停下，后续新消息可以再次由 send 启动。

当前 frame 在完成回调释放后销毁。下一帧的写只会在上一帧完成回调内启动，因此按队列 FIFO 顺序发送，也没有重叠写。`async_write` 成功表示数据已完成本地流写入，不等于远端业务已经处理；本单元用客户端实收字节另行核验。

## 用 A、B 两帧理解队列为什么必要

同一次读完成回调解析到 A、B 两帧时，A 入队后马上启动写 A，`writing_` 为真；读回调并不等待 A，而是继续解析 B。B 入队后发现已有写操作，只留在队列。读回调再续挂下一次接收。

等写 A 的完成回调执行，清除 writing，再启动写 B。B 的数据在等待时由队列拥有，开始发送后转由自己的写回调拥有。服务器只有一个执行回调的线程，所以这几步没有同时读写标志的竞争，但如果删掉 writing 检查，单线程依然可以先后发起两个重叠的异步写；“回调不并发”并不等于“异步操作不重叠”。

## 结束连接时，谁关闭、谁注销、谁释放

`stop()` 现在是幂等的：已停止就返回，否则先设置 `stopped_`、记录待发数与在途写状态、关闭 socket，并清空待发队列。停止后既不续读也不续写。队列中的帧尚未交给网络操作，可以立即丢弃；正在写的帧在回调里，不能提前释放，仍需等完成或取消回调。

注销责任仍只属于读完成回调。写错误发生时，同一 Session 仍有一个挂起或已排队的读结果；写回调调用 stop 关闭 socket，随后读回调先 commit，再走终止分支，从 Server 集合注销。写回调不再调用 remove_session，因此不会与读回调重复删除。

协议错误发生在读回调内部，下一次读取尚未启动，所以由当前读回调 stop 并立即注销。已有写回调可能晚于注销到来，但 self 保证 Session 和发送帧继续存在；它看见 stopped 后只收尾，不再访问 Server。析构要等最后一个读写回调都释放。

`Server::stop()` 仍先关闭监听器，再遍历会话调用 stop；Session::stop 不同步注销，保持遍历期间不删除集合的约定。Server 的说明注释改成“未完成读写共同保活”，不改变栈对象和单线程作用域设计。

这里没有新增 `catch`。非法协议仍在既有 ProtocolError 边界处理，普通网络错误以 error_code 终止一条连接，其他异常仍交给 main。停止原因日志从 `server stopped` 改为 `session stopped`，因为现在也可能由写错误启动同一个停止流程。

## 明确保留的边界

当前 stop 会丢弃待发回复，不等队列排空；客户端必须先读完预期回复，再结束发送方向。若提前发送 FIN 或强制断开，读 EOF 同样会停止会话，不能保证已有待发回复全部送达。对同批“合法帧后跟非法头”，可能已经发出前面一帧，也可能在停止时取消，没有整批事务语义。

当前发送队列没有容量限制、写超时或背压处理。慢客户端持续发而不读时，队列可能增长；这属于当前教学版本的明确简化，不作为已经解决的能力，也不在本轮自动加入复杂控制机制。

发送为每帧增加一个独立 vector 及其所有权对象，不声称零拷贝或性能改善。没有 JSON 业务、Token、逻辑线程、多线程 io_context、strand 或 Qt TCP 管理类。

## 本轮实际验证

2026 年 10 月 25 日，使用 Visual Studio 18 x64、MSVC `19.50.35730.0` 执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --parallel 4
python -B .work/stage04-unit05/smoke.py
```

Release 构建成功。TCP 脚本独立构造 `!HH` 大端序头，按实际回复长度循环读取，并对整个帧序列逐字节比较；不把单次 recv 当成一帧。观察结果：

| 场景 | 本轮实际结果 |
| --- | --- |
| 分片输入 | 头只到 2 字节、头加 1 字节体时均无回复；hello 帧到齐后准确回显 |
| 连续 4 帧 | 英文、UTF-8 中文、1024 字节二进制 body，以及 ID 65535，完整字节与顺序均一致 |
| 队列空后再发 | 后续帧成功回包，写链能够重新启动 |
| 两条正常连接交错发送 | 各自收到独立的准确回显 |
| 在途写加待发帧时协议错误 | 同批 2 帧后附非法 ID，停止日志显示 queued_frames=1、writing=1；待发帧清除，在途回调之后才析构 |
| 读完回复后客户端结束发送 | EOF 后只停止、注销和析构 1 次 |
| 发送期间客户端强制重置 | 小接收缓冲区客户端发送有限的 128 帧后重置，服务端记录 1 条读错误，该会话释放；另一条正常连接继续回包 |
| Ctrl+C | 仍有一条正常连接时退出码为 0，活动数归零，监听端口释放 |

本轮 4 条连接分别记录 `7`、`2`、`1`、`8` 次写启动，完成数逐连接完全相同；日志检查每条连接的 start/end 成对交替，没有停止后续发，没有在写完成前析构。创建、注销和析构均为 `4` 次，未发现重复注销。

需要区分实际覆盖：协议错误场景中，在途写完成回调晚于停止派发，但该次 bytes 已为完整的 9 字节，不能据此声称系统调用被成功取消或这 9 字节已被客户端业务处理。强制重置场景先出现读错误，`Write failed` 为 `0` 条，因此写错误先触发 stop 的分支做了代码检查，但未在本轮被实测触发。Ctrl+C 当时没有在途写，不把它记录为 Ctrl+C 取消写入已验证。

临时脚本、日志、result.json 均在 `.work/stage04-unit05/`，不提交到源码库；协议实现未改，本轮没有重新运行协议 CTest，没有大规模压力或性能测试。旧单元 4 的“正常连接不回包”断言已不适用于当前版本，使用本单元的精确回包验收。

## 手工验收与复述

在项目根目录启动：

```powershell
& ./.work/build/ChatServerProtocol-msvc/Release/ChatServer.exe 14514
```

另一终端发送 `id=1001, body=hello`，循环读取完整的 9 字节再关闭客户端：

```powershell
$tcp = [System.Net.Sockets.TcpClient]::new()
try {
    $tcp.Connect('127.0.0.1', 14514)
    $tcp.ReceiveTimeout = 3000
    $stream = $tcp.GetStream()
    $frame = [byte[]](0x03, 0xE9, 0x00, 0x05, 0x68, 0x65, 0x6C, 0x6C, 0x6F)
    $stream.Write($frame, 0, $frame.Length)
    $reply = [byte[]]::new($frame.Length)
    $offset = 0
    while ($offset -lt $reply.Length) {
        $received = $stream.Read($reply, $offset, $reply.Length - $offset)
        if ($received -eq 0) { throw '回复未收完整，连接已经关闭' }
        $offset += $received
    }
    [System.BitConverter]::ToString($reply)
} finally {
    $tcp.Dispose()
}
```

预期输出 `03-E9-00-05-68-65-6C-6C-6F`。可以再用之前的分片发送方式，把头和体分开写，只有消息完整后才收到这组字节。手工示例的预期来自本轮已验证的同一协议，但上述 PowerShell 片段本身未另行执行。

请能复述：切帧后独立编码入队；无在途写才启动；队头移交给回调独占；完成后才续发；停止只清理等待帧，在途帧等回调；读回调统一注销，最后一个读写回调释放后析构。单元结束后等待验收，不自动进入业务路由或鉴权。
