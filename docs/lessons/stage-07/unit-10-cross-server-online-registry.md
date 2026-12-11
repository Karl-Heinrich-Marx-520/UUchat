# 阶段七单元 10：跨 ChatServer 在线位置登记与租约

单元 10 的代码可以沿着一条主线阅读：**先定义 Redis 里怎样表示一条在线位置，再建立负责登记和续租的对象，最后把它接入 Session 的认证、关闭与 Server 的生命周期。**

下面按照这些改动的依赖顺序展开，同时用一个具体例子跟踪状态变化：用户 `10001` 通过两台 ChatServer 分别建立 Session `S1`、`S2`。为了方便阅读，用 `C1`、`C2` 代替实际的服务实例 UUID。

# 0. 架构设计
分布式系统里有一个出了名难的题——"判断另一个进程是死是活"。
租约系统解决的是分布式系统里最根本的一个问题：如何在一个进程无法确定另一个进程死活的世界里，安全地维护"谁在线、在哪"这个共享状态。

方案 1 ：进程优雅关闭时主动注销。崩溃时没有优雅关闭的机会，它在 Redis 里的记录永远留着。
方案 2：实例间广播心跳。每个实例都要维护所有实例的连接索引——内存和复杂度都爆炸。
方案 3：中心节点记录。中心节点本身成了单点，它也要做高可用，又引入一套共识协议，复杂。
方案 4：租约。每个实例对自己的每条连接，定期在 Redis 上"续一个到期时间"。Redis 只存数据，不判断谁死谁活。

### 租约本质：用时间换确定性
我（实例 1）承诺：只要我还活着，我就会每 5 秒把我的连接续到 15 秒后。如果你（实例 2）看到某条连接的到期时间已经过了，那说明实例 1 至少 15 秒没续租了——它要么死了，要么至少严重失联。此时我有权认定这条连接失效。

- lease > renew_interval，留出容错窗口。15 秒内可以容忍 2 次续租失败（网络抖动、Redis 瞬时慢），第 3 次才真正过期。单次失败是噪声
- 用 Redis TIME 而非本机时钟。多台机器的时钟会漂移。
- 惰性清理，而非主动通知。没有人主动"通知谁死了"。实例 2 查 A 时，顺手把过期的成员删掉。故障处理是"拉"的（查询时发现），不是"推"的（广播通知）

## 1. 原来的架构缺少什么

改动前，每个 ChatServer 只知道自己进程内的连接：

```text
ChatServer 1                          ChatServer 2
─────────────────────────            ─────────────────────────
sessions_                             sessions_
    S1 → Session 对象                    S2 → Session 对象

online_sessions_                      online_sessions_
    10001 → S1                           10001 → S2
```

其中：

- `sessions_` 保存 Session UUID 到 `shared_ptr<Session>`，负责持有本服务的连接对象。
- `online_sessions_` 保存用户 ID 到 Session UUID，负责按用户查找本服务的在线连接。

这两张表都由各自的 Server strand 管理。ChatServer 1 无法直接读取 ChatServer 2 的内存，因此无法回答“用户 `10001` 在整个系统里有几条连接”。

单元 10 增加的共享目录是：

```text
ChatServer 1 ─────┐
                  ├──── Redis 在线位置目录
ChatServer 2 ─────┘
```

Redis 保存位置标识和租约，并不保存 Session 对象。真正的连接仍由各自 ChatServer 的 `sessions_` 持有。Pub/Sub 消息转发继续沿用原来的通道，本单元不改变消息路由方式。

## 2. 首先定义查询结果

新增的 [OnlineSessionRegistry.h](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/OnlineSessionRegistry.h:18) 先定义一条位置：

```cpp
struct OnlineSessionLocation {
    std::string instance_id;
    std::string session_id;
};
```

这两个字段分别回答：

```text
instance_id：连接属于哪一次 ChatServer 进程？
session_id： 它是哪一条 TCP 连接？
```

例如：

```text
{ instance_id = C1, session_id = S1 }
{ instance_id = C2, session_id = S2 }
```

为什么需要两个 ID？`session_id` 能标识连接，但后续若要知道连接属于哪个服务，还需要 `instance_id`。服务重启会生成新的实例 UUID，因此新旧进程也能区分开。

接着定义查询结果：

```cpp
using OnlineSessionLocations =
    std::optional<std::vector<OnlineSessionLocation>>;
```

它表达 3 种情况：

| 返回值 | 含义 |
|---|---|
| 有值，数组非空 | 查询到了有效位置 |
| 有值，数组为空 | 查询成功，但没有有效位置 |
| `std::nullopt` | Redis 查询失败 |

这个区别决定后续业务怎样处理：Redis 不可用时，调用方不能因为没有拿到数组就直接认定用户离线。

## 3. 再确定 Redis 数据结构

[OnlineSessionRegistry.cpp](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:21) 中，`user_key()` 用用户 ID 生成 Redis 键：

```cpp
std::string user_key(std::int64_t user_id) {
    return "uuchat:presence:user:" + std::to_string(user_id);
}
```

用户 `10001` 对应：

```text
uuchat:presence:user:10001
```

这个键保存一个 Redis 有序集合，也就是 ZSET。两条连接登记后可以理解为：

```text
                     ZSET: "uuchat:presence:user:123"
    ┌──────────────────────────────────────────────────────────────┐
    │   member（全局唯一）            score（到期时间戳 ms, double）   │
    ├──────────────────────────────────────────────────────────────┤
    │   "inst-A:sess1"                 1732000000000   ← 最早过期    │
    │   "inst-B:sess2"                 1732000003000                 │
    │   "inst-A:sess3"                 1732000005000   ← 最晚过期    │
    └──────────────────────────────────────────────────────────────┘
                                        ↑
                     逻辑上按 score 升序排列（这就是"有序集合"的含义）
                     同一 member 再 ZADD 是"更新 score"，不是新增
                     score 可重复（同分按 member 字典序做二级排序）
```

`member` 保存“服务实例 UUID + Session UUID”，`score` 保存该连接的租约到期时间，单位是毫秒。

这里选择**每条连接一个成员、每条成员一个到期时间**。这样删除 `C1:S1` 时，`C2:S2` 不受影响；即使 `C1` 崩溃，也不会因为 `C2` 持续在线而让 `C1:S1` 永远保留。

## 4. 声明登记器和它的资源

确定位置如何表示后，[OnlineSessionRegistry](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/OnlineSessionRegistry.h:27) 才有了明确职责：负责向 Redis 登记、续租、查询和删除位置。

它最重要的成员是：

```cpp
std::string instance_id_;

boost::asio::thread_pool worker_{1};
boost::asio::steady_timer timer_{worker_};

sw::redis::Redis redis_;

std::unordered_map<std::string, std::int64_t> local_sessions_;

bool stopping_ = false;
```

依次看它们的作用。

`instance_id_` 是本次 ChatServer 的实例 UUID。写 Redis 成员时，登记器用它与 Session UUID 组合出 `C1:S1`。

`worker_{1}` 是只有 1 个线程的执行池。同步 Redis 命令、续租清单修改和定时器回调都交给它执行。这样 Server strand 和 Session strand 不必等待 Redis 的同步命令返回。

`timer_{worker_}` 是续租定时器。它的回调也由登记 worker 执行，与登记、删除任务共享同一条执行顺序。

`redis_` 是登记器自己的 Redis 客户端。它与 `MessageRelay` 的 Redis 连接分开；`MessageRelay` 负责广播，登记器负责位置目录。

`local_sessions_` 是本进程的续租清单：

```text
Session UUID → 用户 ID

S1 → 10001
```

它与 Server 的两张表的区别是：

| 表 | 保存内容 | 作用 |
|---|---|---|
| `sessions_` | Session UUID → `shared_ptr<Session>` | 持有 Session 对象 |
| `online_sessions_` | 用户 ID → Session UUID | 根据用户找本服务的连接 |
| `local_sessions_` | Session UUID → 用户 ID | 告诉登记器哪些连接需要续租 |

`local_sessions_` 不持有 Session，也不负责发送消息。它只由登记 worker 访问，不需要再为它增加一把锁。

最后，`stopping_` 表示登记器正在退出，避免取消 timer 后又把续租任务重新挂起来。

### 租约常量

头文件还声明：

```cpp
static constexpr auto kLease = std::chrono::seconds(15);
static constexpr auto kRenewInterval = std::chrono::seconds(5);
```

含义是：

- 每条位置写入时，有效期为 15 秒。
- 一轮续租完成后，等待 5 秒再开始下一轮。

因此它不是“所有连接严格每隔 5 秒同时续租”：一轮需要逐条执行 Redis 命令，**实际间隔还包含整轮执行和排队时间**。

## 5. 登记器构造：先准备 Redis，再启动续租

[构造函数](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:27)：

```cpp
OnlineSessionRegistry::OnlineSessionRegistry(std::string instance_id)
    : instance_id_(std::move(instance_id)), redis_(redis_options()) {
    redis_.ping();
    boost::asio::post(worker_, [this] { wait_for_renewal(); });
}
```

顺序是：

1. 保存传入的服务实例 ID。
2. 使用 `redis_options()` 构造登记器自己的 Redis 客户端。
3. 执行 `PING`，确认启动时 Redis 可用。
4. 把 `wait_for_renewal()` 提交给 worker，开始周期续租。

`redis_options()` 使用本机 `127.0.0.1:6379`，连接和命令等待时间设置为 500 毫秒。它沿用项目当前的 Redis 配置，不是一个独立的配置系统。

构造时 `local_sessions_` 还是空的，因此 timer 即使第一次触发，也不会续租任何连接。

## 6. 先实现 `renew()`：怎样写入或刷新一条位置

有了对象后，下一步是实现最核心的 Redis 操作：[renew()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:107)。

首次登记和后续续租都调用它，关键 Lua 如下：

```lua
local now = tonumber(ARGV[3])

redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', now)
redis.call('ZADD', KEYS[1], now + tonumber(ARGV[2]), ARGV[1])
redis.call('PEXPIRE', KEYS[1], ARGV[2])

return 1
```

假设传入的是：

```text
user_id    = 10001
session_id = S1
instance   = C1
当前时间   = T
租约       = 15 秒
```

Lua 的执行顺序是：

1. 找到用户键 `uuchat:presence:user:10001`。
2. 删除 score 小于或等于 `T` 的过期成员。
3. 将成员 `C1:S1` 的 score 写为 `T + 15 秒`。
4. 给整个用户键设置 15 秒 TTL。

如果 `C1:S1` 之前不存在，`ZADD` 新增它；如果已经存在，`ZADD` 更新它的到期时间。因此续租不会生成重复成员。

### 为什么既有 score 又有 TTL

两者处理的范围不同：

```text
score：判断单条连接是否过期
TTL：  整个用户键无人续租后，回收这个键
```

例如 `C1:S1` 已经失效，但 `C2:S2` 仍在续租。`C2:S2` 会刷新整个用户键的 TTL，因此这个键不会过期；`C1:S1` 仍需要靠自己的 score 在查询或续租时被移除。

### 时间从哪里来

[redis_time_ms()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:127) 先调用 Redis 的 `TIME`，把秒和微秒换算成毫秒，再交给 Lua。

这样所有 ChatServer 使用同一个 Redis 时钟，不依赖各台机器的系统时间一致。

本机 Redis 3.0 的限制使代码不能在 Lua 中先调用 `TIME` 再执行写命令，所以现在是：

```text
Redis TIME
    ↓
C++ 换算毫秒
    ↓
执行 Lua：清理过期成员 + 写入租约 + 设置 TTL
```

**Lua 内部的操作是连续执行的；获取时间和执行 Lua 是两次 Redis 命令，不是一个整体原子操作。** 两次命令之间存在时间间隔，所以这里得到的是近似在线状态。

## 7. 实现 `add()`：首次登记后加入续租清单

有了 `renew()` 后，[add()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:51) 可以复用它：

```cpp
boost::asio::post(worker_,
    [this, user_id, session_id = std::move(session_id),
     on_added = std::move(on_added)] {
        bool added = false;

        try {
            renew(user_id, session_id);
            local_sessions_.emplace(session_id, user_id);
            added = true;
        } catch (const sw::redis::Error& error) {
            // 记录错误
        }

        on_added(added);
    });
```

这里不要把 `post()` 理解成“立即执行 Redis 命令”。它的实际顺序是：

```text
调用 add() 的线程
    → 提交任务
    → 返回

登记 worker
    → 取到任务
    → 执行 renew()
    → 成功后加入 local_sessions_
    → 调用 on_added(true)
```

顺序中有一个设计点：**先写 Redis，成功后再把连接加入续租清单。** 如果首次登记失败，就没有有效位置需要维持；回调返回 `false`，由 Server 决定认证结果。

完成回调运行在登记 worker，而不是 Server strand。它不能直接修改 Server 的 `sessions_` 和 `online_sessions_`；后面接入 Server 时，需要把结果投回 Server strand。

## 8. 实现 `remove()`：先停止续租，再删除 Redis 成员

[remove()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:70) 也只是先提交任务：

```cpp
boost::asio::post(worker_, [this, user_id, session_id = std::move(session_id)] {
    local_sessions_.erase(session_id);

    try {
        erase(user_id, session_id);
    } catch (const sw::redis::Error& error) {
        // 记录失败，等待租约过期
    }
});
```

它先从 `local_sessions_` 删除 `S1`：

```text
删除前：S1 → 10001
删除后：清单中不再有 S1
```

然后调用 `erase()`：

```cpp
redis_.zrem(user_key(user_id), instance_id_ + ":" + session_id);
```

也就是精确删除 Redis 中的：

```text
C1:S1
```

这样 `C2:S2` 保留。

为什么先删除续租清单？因为即使 Redis 删除命令失败，也不能让下一轮定时任务继续为 `S1` 刷新租约。停止续租后，Redis 中的残留成员最终会失效。

登记、续租和注销都进入同一个 worker，所以它们不会并发修改 `local_sessions_`。这里需要记住：**worker 的串行性只保护登记器自己的任务顺序；Session 是否仍然有效，还需要 Server 在认证回程时检查。**

## 9. 实现续租定时器

[wait_for_renewal()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:133) 的主体是：

```cpp
timer_.expires_after(kRenewInterval);

timer_.async_wait([this](const boost::system::error_code& error) {
    if (error == boost::asio::error::operation_aborted || stopping_) {
        return;
    }

    try {
        for (const auto& [session_id, user_id] : local_sessions_) {
            renew(user_id, session_id);
        }
    } catch (const sw::redis::Error& failure) {
        // 记录错误，下一轮重试
    }

    wait_for_renewal();
});
```

执行过程是：

1. 定时器等待 5 秒。
2. 到期后，在登记 worker 中遍历 `local_sessions_`。
3. 每条连接调用一次 `renew()`。
4. 本轮完成后再次调用 `wait_for_renewal()`，安排下一轮。

如果 Redis 在某一轮发生错误，登记器保留清单，下一轮再尝试；当前代码在一轮中遇到第一个 Redis 异常后，就结束本轮，后面的连接等下一轮处理。

所以这里的 `local_sessions_` 就可以理解为你前面说的**“向 Redis 发送续租心跳的清单”**。不过它只能说明 ChatServer 当前仍认为 Session 需要续租；客户端是否活跃仍由 Session 的 45 秒空闲超时机制判断。

## 10. 实现 `find()`：查询用户的有效位置

[find()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:83) 同样把任务提交给登记 worker，然后执行：

```lua
redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', ARGV[1])
return redis.call('ZRANGE', KEYS[1], 0, -1)
```

如果 Redis 当前保存：

```text
C1:S1 → 已过期
C2:S2 → 未过期
```

查询先删除 `C1:S1`，再返回：

```text
C2:S2
```

C++ 收到字符串后，按冒号拆分成：

```cpp
OnlineSessionLocation{
    .instance_id = "C2",
    .session_id = "S2",
};
```

查询成功就返回数组；Redis 报错则返回 `std::nullopt`。这使后续业务能分清“查询成功但无人在线”和“位置目录不可用”。

## 11. 将登记器接入 Server

登记器自身具备了能力，下一步才是让 Server 持有它。

[Server.h](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/Server.h:85) 增加：

```cpp
std::unique_ptr<OnlineSessionRegistry> online_registry_;
```

所有权关系是：

```text
main
 └── Server
      ├── MessageRelay
      └── OnlineSessionRegistry
           ├── worker
           ├── timer
           ├── Redis 客户端
           └── local_sessions_
```

Server 独占登记器；其他对象调用 Server 的入口，不各自创建登记器。

### 复用服务实例 ID

`MessageRelay` 原来已经有 `instance_id_`，用于过滤本服务发布的广播。本次在 [MessageRelay.cpp](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/MessageRelay.cpp:69) 提供只读入口：

```cpp
const std::string& MessageRelay::instance_id() const noexcept {
    return instance_id_;
}
```

然后 [Server 构造函数](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:24) 用它构造登记器：

```cpp
relay_(std::make_unique<MessageRelay>(...)),
online_registry_(std::make_unique<OnlineSessionRegistry>(
    relay_->instance_id()))
```

登记器保存的是 ID 副本。这样同一次 ChatServer 进程在消息广播和位置目录中使用同一个身份，但两个对象的 Redis 连接和职责仍然分开。

CMake 同时把 `OnlineSessionRegistry.h` 和 `.cpp` 加入 ChatServer 目标，让新类参与构建。

## 12. 修改 Server 在线登记：先 Redis，后本地索引

原来 `Server::register_online_session()` 只需要在 Server strand 中登记：

```text
用户 ID → Session UUID
```

现在 [register_online_session()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:65) 改成一个异步往返。

### 第一步：进入 Server strand，检查连接

```cpp
asio::post(strand_, ...);
```

进入 Server strand 后，先检查：

```cpp
if (!sessions_.contains(session_id) || !acceptor_.is_open()) {
    on_registered(false);
    return;
}
```

这一步确认连接仍在 Server 的所有权表中，且服务还没有停止接受连接。若 Session 已经注销，就不再创建 Redis 位置。

### 第二步：提交给登记器

```cpp
online_registry_->add(user_id, session_id, ...);
```

登记器随后在自己的 worker 中写 Redis，并把 `S1 → 10001` 加入续租清单。

此处还创建 work guard，目的是在 Redis 往返期间，让底层网络 `io_context` 在正常收尾时仍有工作可处理，保证结果能够投回网络侧。

### 第三步：结果投回 Server strand，再检查一次

Redis 结果回来时，代码不会直接在登记 worker 修改本地表，而是：

```cpp
asio::post(strand_, ...);
```

回到 Server strand 后再次检查登记是否成功、Session 是否还在、服务是否仍开启。

为什么前后检查两次？因为中间隔着一次异步 Redis 操作。提交时连接还在，不代表 Redis 返回时连接仍然在。

如果等待期间连接关闭，Server 就调用：

```cpp
online_registry_->remove(user_id, session_id);
```

清理这条位置，然后返回 `false`。即使 Redis 实际写入成功但结果未能正常确认，也会尝试删除；删除失败时由租约收尾。

### 第四步：建立本地在线索引

确认成功且连接仍在后：

```cpp
online_sessions_.emplace(user_id, session_id);
```

此时状态是：

```text
Redis：
    10001 → C1:S1，带租约

登记器：
    local_sessions_[S1] = 10001

Server：
    online_sessions_ 中有 10001 → S1
```

然后调用 `on_registered(true)`，让 Session 继续完成认证。

注意：当前代码中的 `notify_peer_presence()` 仍只根据本服务连接的首条、末条变化通知订阅者，并没有改为跨服务状态。

## 13. 修改 Session 认证：等登记完成才返回成功

接入 Server 后，再修改 [Session::dispatch_next()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Session.cpp:284) 的认证成功路径。

Token 验证结果返回 Session strand 后，先暂时保存身份：

```cpp
self->user_id_ = result.authenticated_user_id;
```

随后调用：

```cpp
server.register_online_session(user_id, session_id, ...);
```

这个期间当前业务请求仍处于处理状态，Session 的请求队列不会推进下一条普通业务。

Server 完成登记后，回调再 `post` 回 Session 自己的 strand：

```text
Session strand
    → Server strand
        → 登记 worker
            → Server strand
                → Session strand
```

回到 Session strand 后：

- 如果 Session 已停止，就不再发送响应。
- 登记成功，发送原来的 `2012` 认证成功响应。
- 登记失败，清除暂时绑定的 `user_id_`，发送 `2099` 错误响应，错误码为 `1008 authentication_unavailable`。

这保证客户端收到认证成功时，Redis 在线位置和本地在线索引都已经建立。

暂时绑定 `user_id_` 还有一个用途：如果登记等待期间 Session 被关闭，`stop()` 能把用户 ID 一并交给 Server，便于清理已经提交或可能完成的 Redis 登记。

## 14. 修改 Session 关闭路径：精确注销位置

[Session::stop()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Session.cpp:61) 仍负责自己的连接关闭：

```cpp
self->idle_timer_.cancel();
self->socket_.close();
self->server_.remove_session(self->id_, self->user_id_);
```

它把 Session ID 和可选用户 ID 交给 Server。

本次在 [Server::remove_session()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:115) 中增加：

```cpp
if (user_id) {
    online_registry_->remove(*user_id, session_id);
    // 继续清理本地 online_sessions_
}

sessions_.erase(session_id);
```

实际状态变化是：

```text
Server strand：
    提交 Redis 注销
    删除 online_sessions_ 中这条连接
    删除 sessions_ 中这条连接的持有

登记 worker：
    删除 local_sessions_ 中这条续租记录
    删除 Redis 中的 C1:S1
```

Redis 删除是异步任务，因此它不要求先完成，Server 才能删除本地表。删除 `sessions_` 中的 `shared_ptr` 也不代表 Session 必然立刻析构；还要等其他在途回调持有的 `shared_ptr` 释放。

如果 `S1`、`S2` 属于同一个用户，关闭 `S1` 时只移除 `S1`。`S2` 的对象、在线索引和租约都不受影响。

## 15. 接入查询入口和退出收尾

[Server::find_online_sessions()](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:103) 把查询交给登记器，并在完成后把结果投回 Server strand：

```text
调用方
  → OnlineSessionRegistry::find()
      → 登记 worker 查询 Redis
          → Server strand 执行完成回调
```

这个入口已经具备跨服务查询能力，但当前 `watch_peer_status()` 仍读取本地 `online_sessions_`，因此客户端在线状态还没有使用它。

最后是 [OnlineSessionRegistry 析构](/D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/OnlineSessionRegistry.cpp:34)：

1. 向登记 worker 提交收尾任务。
2. 设置 `stopping_`，取消 timer。
3. 尽力删除清单里剩余的 Redis 成员。
4. 调用 `worker_.join()`，等待 worker 退出。

取消 timer 后，其完成回调仍可能被调用，但回调看到取消状态或 `stopping_` 后会返回，不再安排下一轮。`join()` 保证登记器成员销毁前，worker 已经结束对它们的访问。

如果进程被强制结束，析构不会执行；此时不再续租，其他服务查询到该用户时会清理过期成员，或者在没有任何续租时由整个用户键的 TTL 回收。

## 16. 把整个单元串起来

用户 `10001` 在 ChatServer `C1` 上建立连接 `S1` 时：

```text
TCP 接入
  → Server::sessions_[S1] 持有 Session

Token 验证成功
  → Session 暂时绑定 user_id = 10001
  → Server 提交在线登记
  → 登记 worker 调用 renew()
  → Redis 写入 C1:S1，到期时间 = 当前时间 + 15 秒
  → local_sessions_[S1] = 10001
  → Server 的 online_sessions_ 加入 10001 → S1
  → Session 返回 2012 认证成功

正常运行
  → 登记器等待 5 秒
  → 遍历 local_sessions_
  → 更新 C1:S1 的到期时间

正常断开
  → Session::stop()
  → Server 清理本地索引和连接持有
  → 登记器停止为 S1 续租
  → Redis 删除 C1:S1

ChatServer 崩溃
  → 无法主动注销
  → C1:S1 不再续租
  → 租约到期后，查询或后续续租清理该成员
```

这个单元建立的是**位置目录和租约机制**。它没有让客户端在线状态自动变成跨服务状态，也没有让消息按实例 ID 定向投递。目录只说明连接位置近期仍被维护，不能保证远端 TCP 一定可用或消息一定送达。

单元文档记录了 MSVC 构建、双服务多连接登记、精确注销、续租与崩溃后过期验证；本次是沿当前源码讲解，**没有重新运行验证**。