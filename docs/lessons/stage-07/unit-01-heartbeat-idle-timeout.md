# 阶段七单元 1：心跳与失联 Session 清理

2026 年 11 月 17 日。阶段六及补充单元 16 已验收，补充分支以 `b8fe773` 合入 `main`；从该版本创建 `stage/07-presence-concurrency`。本单元只建立单 ChatServer 的连接存活检测，用户已验收并授权开始单元 2。

## 1. 原实现为什么不能及时发现失联

先看 `server/ChatServer/src/Session.cpp`：`start()` 只启动读取，读写失败会进入 `stop()`，后者关闭 socket、清队列，再请 Server 删除本条 UUID 和在线索引。客户端正常关闭通常会触发 EOF，但网络黑洞、设备休眠等情形可能没有立即到来的 FIN/RST，因此读操作可以一直等待，服务端仍保存 Session 与在线索引。

TCP 已连接是内核状态，不等于远端应用最近还在运行。心跳是客户端定期发送的应用层完整帧，空闲超时是服务端对“最近是否收到活动”的本地判断。超时只能说明在约定期限内没有观测到活动，不能证明对方设备永久离线；调度延迟、客户端 UI 阻塞和网络延迟都可能导致关闭。

参考目录 `llfcchat/开发文档/day35心跳逻辑.md` 使用全局扫描并涉及跨服状态。当前项目已有每连接 strand，直接由每个 Session 拥有自己的定时器，可以避免全局扫描访问各 Session 的活动字段。Asio 学习笔记 4 的共享生命周期和受控退出原则继续保留，不引入教程的全局状态、分布式锁或单连接踢人策略。

## 2. 先确定协议与可验证边界

`server/ChatServer/include/MessageProtocol.h` 新增连接控制编号：

| 帧 | 正文 | 行为 |
|---|---|---|
| `2121` | `{}`，要求为合法 JSON 对象 | 已认证 Session 直接回应心跳 |
| `2122` | `{"error":0,"msg":"ok"}` | Qt 接收后结束本次帧处理，不更新业务状态 |
| `2099` | `error=1005, request_id=2121` | 未认证心跳被拒绝，不查 Redis/MySQL |

仍是原有 ILV 和 1024 字节正文限制。认证后 Qt 每 15 秒发送心跳，服务端连续 45 秒未收到完整 ILV 帧就关闭本条连接。普通完整业务帧也更新活动；半帧字节、服务端写成功、向该用户推送消息都不更新活动。这里的完整指通过 ILV 头与长度校验，普通业务的 JSON 和权限仍由 Dispatcher 校验；不是“业务必须成功才算活动”。非法心跳 JSON 在 Session 的协议错误边界终止连接。

45 秒从连接启动起计，未认证连接也有空闲限制，但它不是独立的绝对认证截止时间。心跳在认证结果绑定到 Session 之后才能成功；本单元 Qt 在收到 `2012` 后才启动，不承诺把认证和心跳连续发在一起时心跳会等待身份绑定。

## 3. 在 Session 中声明连接自己的时间与定时器

`server/ChatServer/include/Session.h` 新增 `<boost/asio/steady_timer.hpp>`、`<chrono>`，在 `strand_` 后声明：

```cpp
boost::asio::steady_timer idle_timer_;
std::chrono::steady_clock::time_point last_activity_;
```

定时器是成员，由 Session 直接拥有；时间点只在本 Session strand 读取和更新，不需要原子或互斥锁。`steady_clock` 表示单调时间，不受系统日期校时影响，适合测量持续间隔。它不作为数据库时间，也不跨机器比较。

同时声明两个私有方法：`wait_for_idle_timeout()` 管理唯一的超时等待；`handle_heartbeat(const protocol::Frame&)` 处理连接控制帧。Server 和 Router 引用、解码器、发送队列及身份字段均保持原有职责。

构造函数在创建 `strand_` 后以 `idle_timer_(strand_)` 构造定时器。这里是把相同 strand 执行器交给 timer，因此它的完成回调与读、写、stop 状态访问串行；不需要每次 `async_wait` 再写一层 `bind_executor`。没有新增线程。

## 4. start 启动两条异步链

`Session.cpp` 的局部常量 `kIdleTimeout` 为 45 秒。`start()` 仍取得 `shared_from_this()` 后通过 `dispatch(strand_, ...)` 进入连接执行器，内部先记录 `steady_clock::now()`，再调用 `wait_for_idle_timeout()`，最后调用 `read_next()`。

此时有两个互相独立的等待：socket 等字节，timer 等截止时间。二者均由现有 I/O worker 执行完成回调，strand 使同连接状态不会并行修改。timer 和读取各自捕获 `self`，即使 Server 已删去所有权表中的引用，在途回调仍能安全收尾。

## 5. 读出完整帧时更新活动，并分开控制帧和业务帧

`Session::handle_read()` 仍先 `decoder_.commit(bytes)`，再循环 `try_pop()`。本单元只在每次成功取得完整帧后增加：

```cpp
last_activity_ = std::chrono::steady_clock::now();
if (frame->id == protocol::kHeartbeatRequest) {
    handle_heartbeat(*frame);
} else {
    dispatch(std::move(*frame));
}
```

时间更新发生在 I/O strand，不等待数据库任务执行完毕。仅收到头的一部分或正文片段时 `try_pop()` 返回空，因而不能靠不断发半帧延长寿命。服务端主动投递沿原 `deliver()` 路径，完全不修改 `last_activity_`，因为服务端写出字节不证明客户端应用仍在发送。

心跳绕过请求队列和 LogicRouter，普通业务仍按到达顺序入队、每连接一条在途业务。心跳响应可以早于前面耗时业务的响应，这正是控制帧的语义；客户端按编号识别，业务确认之间的原有顺序不变。

## 6. handle_heartbeat 只处理连接控制，不依赖存储

先检查本 Session 的 `user_id_`。未绑定时通过现有 `send()` 返回 `2099/1005`；这里借用原有错误码和 JSON 契约，不新增认证服务、不再次查询 Token。已绑定时使用 `nlohmann::json::parse(request.body, nullptr, false)`，解析失败会得到 discarded 值，通过 `is_object()` 统一判断；不是对象则抛 `ProtocolError`，由现有读回调捕获并 `stop()`。

合法心跳调用：

```cpp
send(protocol::kHeartbeatResponse, R"({"error":0,"msg":"ok"})");
```

回应仍经原发送队列排队，不直接操作 socket，因此不会与业务响应并发启动两个 `async_write`。无需新增业务身份、数据库查询或逻辑 worker；若前面业务正在同步 SQL 等待，I/O strand 仍可收取心跳并排入回应。若发送队列自身拥塞，回应也可能延迟，本单元不增加队列优先级或容量控制。

## 7. 到期只重查最新活动，不在每个包上取消重挂

`wait_for_idle_timeout()` 先调用：

```cpp
idle_timer_.expires_at(last_activity_ + kIdleTimeout);
idle_timer_.async_wait([self = shared_from_this()](const auto& error) { /* ... */ });
```

每个 Session 只有一个在途 timer 等待。收到活动只更新时间点，不立刻取消旧等待。例如 t=0 启动，t=15 和 t=30 收到心跳，t=45 的等待仍会完成；回调检查发现只空闲了 15 秒，就以最新活动 t=30 加 45 秒，继续等到 t=75。这样避免每个帧都产生一次取消回调，同时仍按最后活动计算超时。

回调顺序是：取消结果或 `stopped_` 已置位直接返回；其他 timer 错误交给既有 I/O worker 异常边界；正常到期时比较 `now - last_activity_`。达到阈值记录日志并调用 `stop()`，尚未达到则再次调用本方法，建立下一个等待。若事件循环很忙，实际执行可以晚于截止时间，因此这里不是硬实时保证。

## 8. stop 取消定时器，现有注销路径继续负责在线索引

在 `Session::stop()` 的 strand 回调里，仍先用 `stopped_` 保证幂等；本单元在关闭 socket 前增加 `idle_timer_.cancel()`。取消不会同步执行完成回调，也不会立即销毁 Session；取消回调稍后取得 `operation_aborted`，退出并释放自己的 `self`。

如果 timer 已到期并排进 strand，取消也不保证把已成功的结果改成取消，所以回调还检查 `stopped_`。这不是重复清理：它阻止已经停止的连接重挂 timer。若由超时回调自己调用 stop，则当前等待已完成，cancel 后不再重挂。

之后仍清请求与待发送队列，调用 `server_.remove_session(id_, user_id_)`。Server strand 只删这一条 UUID，不删同账号其他连接；在途读回调仍要 commit 实际字节并退出，在途业务仍可完成已提交投递，但发起方响应在停止后丢弃。timer 不改变原先这些生命周期约束。

正常停服时 Server 遍历连接调用 stop，socket 等待与 timer 等待都被取消，回调释放完后 I/O 才能自然收尾；不能只关 socket 却让 timer 持续重挂。

## 9. Qt 维护一个随连接认证状态启停的 QTimer

`client/UUchat/chatconnection.h` 前置声明 `QTimer`，新增 `heartbeat_timer_`，它与 socket 一样是 `ChatConnection` 的 QObject 子对象，销毁连接对象时自动销毁。`chatconnection.cpp` 引入 `<QTimer>`，新增匹配的 `2121/2122` 常量，构造时 `new QTimer(this)` 并设为 15000 毫秒。

timeout 回调在已有 Qt UI 线程执行，只在 `is_authenticated()` 时调用 `send_frame(2121, QJsonObject{})`。ILV 不允许零长度正文，`{}` 是 2 字节 JSON，继续复用编码与 Qt socket 发送缓冲，不使用后台网络线程。

成功处理 `2012` 的分支在清 Token 后、发出 `authenticated` 前启动 timer。之后页面初始化和各类查询照常发生；心跳不会占用 `pending_message_` 或任何分页游标。新增 `2122/error=0` 分支直接返回，不发消息信号、不更新未读或 SQLite。

统一 `reset()` 的第一步停止 Qt timer，再清连接状态、各类在途请求并 abort socket。退出登录、换账号、网络错误和服务端超时断开都沿这条路径，因此旧连接不再发送心跳，新登录收到认证成功后重新计时。本单元客户端只发送并识别回应，没有“等待 pong 超时主动断线”的第二套计时，也没有自动重连；完全双向黑洞时，本地窗口不保证同步于服务端关闭时刻发现断线。

## 10. 运行流程、验证与剩余边界

```text
Qt 认证成功 → QTimer 每 15 秒 → 2121 {}
    → Session 切出完整帧、更新 last_activity_
    → Session strand 校验身份和 JSON → 原发送队列 → 2122
    → Qt 识别响应，不修改业务状态

Session timer 到期 → 比较单调时钟与 last_activity_
    ├─ 尚未空闲 45 秒 → 按最新活动计算下一截止时间
    └─ 已超时 → stop → cancel timer + close socket
                     → Server strand 删除本条 UUID 与在线索引
```

对象依赖仍是 main 持有 Server、Router，Server 持有各 Session，Session 借用 Server 和 Router；新增的 timer 属于 Session，Qt timer 属于 ChatConnection。数据库、逻辑线程数、在线索引结构、消息存储和双方多连接同步均未改动。

本机 MSVC Release ChatServer、正式 Qt 与使用当前客户端源码的观察程序构建通过。真实服务与两个 Qt 进程按实际 15/45 秒约定验证空闲心跳保活、丢弃心跳但保持 TCP 打开后的超时清理；另验证完整业务帧续期、半帧不续期（观测约 45.03 秒）、未认证心跳拒绝、SQL 写入等待时心跳仍可回应、同账号其他连接不受影响和正常停服的定时器取消与在线索引收尾。临时账号、消息、Token 与测试进程已清理，原有服务状态恢复。新版本 Qt 需要与支持 `2121/2122` 的 ChatServer 配套；旧客户端在持续空闲后会被新服务端关闭。15/45 秒为本单元固定约定，未增加配置框架、在线状态 UI、StatusServer、多 ChatServer、自动重连、绝对认证截止或队列背压。

后续状态：用户已验收本单元；客户端接收方向无响应检测由[单元 2](unit-02-client-response-timeout.md)补齐。本文件关于没有客户端回应超时的说明记录本单元交付时的边界。
