# 阶段七单元 8：跨 ChatServer 私聊消息转发

## 1. 原问题和本单元边界

每个 ChatServer 的 `Server` 都拥有自己的 `sessions_` 和 `online_sessions_`。原来的 `Session::dispatch_next()` 在逻辑线程保存消息后，将 `PendingDelivery` 交给当前 Server；`Server::deliver_message()` 在 Server strand 查找本进程中的用户连接，再让每条 Session 在自己的 strand 发送。如果接收方连接另一台 ChatServer，发送方所在服务查不到它，尽管 MySQL 已保存消息，对方也不能实时收到通知。

本单元只扩展私聊消息 `2023`。两台 ChatServer 共享原有 MySQL、Redis 和同一 GateServer 签发的 Token，分别监听本机不同端口；每台 Server 仍独占自己的连接索引，在线状态与好友通知仍只覆盖本进程。客户端需要在本次验证中分别连接不同端口，当前没有服务发现或自动选择服务器。

## 2. 为什么选择广播，再本地筛选

本单元使用 Redis Pub/Sub 的共同频道 `uuchat:chat:message`。发送服务不知道对方连接在哪台机器，于是将一次投递广播给所有订阅服务；每个服务在自己的 Server strand 查找目标用户，仅向本地已认证连接发送。这样暂时不需要维护跨服务在线索引、服务租约或失效清理。

来源服务先走原来的本地投递，再发布广播；每个实例有随机 `instance_id_`，广播附带来源 ID，收到自己发出的广播时忽略。这保证正常情况下同一条本地连接只收到一次，同时 Redis 发布失败时本地投递仍能继续。广播成本随服务数量增长，适合当前学习规模，不表示已经实现大规模服务发现或负载均衡。

Redis Pub/Sub 只推给当时在线的订阅连接，不保存消息，也没有送达确认。断线期间或发布失败的远端通知可能丢失；MySQL 已保存的消息仍可通过原有补读和历史查询恢复，补读的具体时机由客户端现有逻辑决定。两组业务线程并发发布时，跨服务推送顺序也不作为数据库消息 ID 顺序的保证。

## 3. Server 如何拥有转发组件

`server/ChatServer/include/MessageRelay.h` 新增 `MessageRelay`，由 `Server` 的 `unique_ptr` 拥有。构造时 Server 将回调传入 relay，回调只调用 `deliver_message()` 提交本地投递，不直接访问 Server 的在线索引。`Server.cpp` 的构造函数创建 relay；relay 在独立订阅线程取得 Redis 订阅确认后才完成构造，因此服务开始监听客户端时已经订阅。首次订阅失败会使 ChatServer 启动失败。

`CMakeLists.txt` 把新头文件和实现加入 ChatServer；项目已有的 Redis 依赖同时提供 redis++ 和 hiredis。Server 显式析构并在停止时等待 relay 的订阅线程结束，避免订阅线程在 Server 销毁后调用回调。正常关闭还需原有 I/O work guard 等在途业务和投递任务收尾。

## 4. 消息从逻辑线程走到 Redis

`Session::dispatch_next()` 在 LogicContext strand 收到 `DispatchResult` 后，原来调用 `server.deliver_message()`；现在改为调用 `server.route_delivery()`。Dispatcher、数据库事务及 PendingDelivery 的生成方式不变，只有成功新建消息才产生 `2023` 投递动作，重复请求不会再次生成广播。

`Server::route_delivery()` 首先调用原有 `deliver_message(delivery)`，提交一份本地投递；对于通知 ID 为 `2023` 的动作，再调用 `relay_->publish()`。好友申请和处理通知仍只走本地路径。`publish()` 将来源实例 ID、目标用户 ID 和原通知正文编码为 JSON，使用 redis++ 的独立发布连接池同步执行 `PUBLISH`；它在业务逻辑线程执行，不阻塞 Server strand，但会占用该逻辑线程直至发布完成或超时。

发布异常只写日志，不反向修改已经提交的消息，也不把已保存的消息伪装成失败。发布与客户端 `2022` 确认的先后受线程调度影响，客户端仍依靠消息 ID 合并推送和确认。

## 5. 订阅线程如何回到 Session

`MessageRelay::consume()` 独占一条 hiredis 订阅连接，先通过`redisConnectWithTimeout("127.0.0.1", 6379, timeout)` 建立 TCP 连接，接着调用`redisCommand(context, "SUBSCRIBE %s", kChannel)` 发送 `SUBSCRIBE` 并读取确认，再用 `select()` 等待 socket 可读，读取 Redis 回复并解析广播。因为订阅连接和发布连接分开，阻塞等待订阅不会占用业务连接。等待使用短超时，让停止标志有机会生效；订阅连接断开后，该线程等待一段时间并重新建立订阅，断线窗口的广播不会补发。

收到广播后，订阅线程读取来源 ID、目标用户和正文；来源是本实例则跳过。对于其他实例，它将 `PendingDelivery` 交给构造时传入的回调。回调进入 `Server::deliver_message()`，该函数通过 `post()` 把数据交给 Server strand；只有 strand 回调才查 `online_sessions_` 和 `sessions_`。每个匹配的 Session 获得帧副本，再进入其自身 strand 和发送队列。订阅线程不持有 Session，也不直接访问索引。

## 6. 完整执行顺序与验证

A 在服务 1 发送消息后，LogicContext 保存 MySQL 记录，Dispatcher 生成发给 A 和 B 的 `PendingDelivery`。服务 1 各自执行本地投递并发布广播；服务 1 收到自己的广播时忽略，服务 2 收到后在自身在线索引中查找 A、B 的连接并发送。双方有多条连接时，每台服务只负责本地连接；接收方离线时没有在线目标，但数据库记录仍保留。

MSVC Release ChatServer 构建通过。真实 MySQL、Redis、GateServer 和两个 ChatServer 联调时，A、B 分布在两台服务的 5 条连接各收到一次通知，数据库只有一条消息；重复请求不再次广播，订阅连接被主动断开后能够重新订阅并恢复后续消息，接收方离线时消息仍保存。测试进程、账号和消息已清理，原服务状态已恢复。

本单元没有跨服务好友通知、在线状态汇总、服务器地址分配、广播持久化或投递重试；也没有吞吐量压测。服务启动依赖 Redis 订阅成功，运行期间 Redis 故障会影响跨服务推送，订阅恢复不补发断线期间的事件。

## 7. 为什么需要两个Redis客户端？

因为` publish` 和 `subscribe` 这两个操作对连接要求几乎是完全相反的。用一个客户端库无法同时把两件事都做好。

| 维度 | 发布端 `publisher_` | 订阅端 `consume()` |
|------|---------------------|---------------------|
| 谁调用 | **任意逻辑线程**（多个） | **唯一的订阅线程** |
| 连接数量 | **连接池**（可能很多条） | **独占 1 条** |
| 是否线程安全 | **必须**（并发 publish） | 不需要（单线程独占） |
| 阻塞行为 | 发完就走（同步但短） | **长期阻塞等消息** |
| 生命周期 | 短、频繁复用 | 长、持续到程序退出 |
| 失败处理 | 记日志，不致命 | 必须能检测 + 重连 |
| 停止方式 | 随时可停 | **必须能优雅中断** |
| 用的库 | `sw::redis++`（高封装） | `hiredis`（裸 C 库） |

####  publish 需求：多线程并发+连接池
如果只用一条 hiredis 连接，hiredis 的 redisContext 不是线程安全的，多个线程同时调用 `redisCommand` 同时读写同一socket就会错乱。而`sw::redis::Redis` 内部维护一个连接池，每个线程调 publish() 时自动从池里借一条空闲连接，用完还回，多线程并发调用是安全的。

#### subscribe 需求：独占+长阻塞
虽然用 redis++ 的 Subscriber 也能做订阅，但它会带来两个致命问题：
1. consume() 没有优雅停止机制，该方法在默认情况下会永久阻塞，直到收到消息或连接断开
2. 断线重连是黑盒，redis++ 内部会重连，但你无法在重连前后插入自己的逻辑（比如日志、监控、告警）。本代码里"断线 → 记 warn → 等 500ms → 重建上下文"每一步都是显式的

## 8. 为什么 `consume()` 需要两个 while 循环？

**一句话答案**：

> 因为**"连接的生命周期"和"消息的处理"是两个不同层次的事情**，各有各的循环条件和退出逻辑。外层负责断线重连，内层负责单条连接上的消息消费。

```cpp
while (!stopped_) {                 // 外层：断线重连
    try {
        auto context = subscribe(); // 建连 + SUBSCRIBE
        // ...
        while (!stopped_) {         // 内层：单条连接上消费消息
            select(...);
            redisBufferRead(...);
        }
    } catch (const std::exception& error) {
        // 记录、等待、回到外层重新 subscribe()
    }
}
```

| 层次 | 管什么 | 循环条件 |
|------|--------|----------|
| **外层 while** | **连接的生命周期**：建立 → 使用 → 失败 → 重建 | `!stopped_` |
| **内层 while** | **一条连接上的消息处理**：等待 → 读取 → 投递 | `!stopped_` |

**如果只用一个 while，会有两个问题：**

- 建连放在循环内部：`select` 等 200ms 超时后 `continue`，又会执行一次 `subscribe()`，频繁重建连接和数据被反复切换。
- 建连放在循环外部：连接断开后没有自然回到建连步骤的路径，只能在 `catch` 里硬塞重建逻辑，更混乱。

`initial` 用来区分两种场景：首次建连成功时 `set_value()` 让构造函数返回，失败时 `set_exception()` 让启动立即失败；运行中重连则只记录警告、等待 500ms 后重试，不再通知主线程。

> **一句话记住**：外层 while 管"连接"——断了就重新连；内层 while 管"消息"——连上了就不断收。两层循环 = **重试层 + 工作层**。
