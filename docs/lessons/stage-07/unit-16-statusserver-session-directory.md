# 单元 16：StatusServer 提供 Session 位置目录

本单元给 StatusServer 增加 Session 位置的登记续租、精确注销和按用户查询接口。用户于 2026 年 11 月 27 日验收单元 15 后开始本单元；本单元已完成实现与本机核心验证，等待用户验收。

本次只建立服务端目录边界。ChatServer 仍由 `OnlineSessionRegistry` 直接读写 Redis，尚未改成调用这些 RPC。下一单元再增加 `SessionClient`，并按已确定的命名把 `OnlineSessionRegistry` 改为 `SessionLease`；当前没有提前完成这一步。

## 1. 为什么在节点目录旁增加 Session 目录

单元 15 之后，StatusServer 的 `NodeDirectory` 已能回答“有哪些仍在续租的 ChatServer，给新登录分配哪一个地址”。但它无法回答“用户 10002 当前在哪些 ChatServer 上有连接”。后一类数据仍由 ChatServer 的 `OnlineSessionRegistry` 直接访问 Redis。两种目录的对象不同：节点目录的主键是实例 ID；Session 目录按用户组织，每个用户可以有多个实例、每个实例又可以有多个 Session。

要把用户位置规则也交给 StatusServer，首先需要让 StatusServer 自己具备对应接口，随后才能替换 ChatServer 的调用方。本单元将现有 Redis 规则封装进 `SessionDirectory`，不另造一份内存在线表，也不引入新的租约格式。这样下一步替换客户端时，旧连接记录与新接口能读写相同的数据。

本次新增路径是：

```text
RPC 调用方
  → StatusServiceImpl：检查请求，转换 RPC 与普通 C++ 对象
  → SessionDirectory：执行位置登记、注销、查询
  → Redis：保存各 Session 的租约
```

现有实际业务路径仍然是 `ChatServer → OnlineSessionRegistry → Redis`。节点登记、GateServer 节点分配、TCP 认证、在线状态订阅和 Pub/Sub 广播没有切换。本单元验收目标是新 RPC 本身可以完整操作目录，并与现有 Redis 记录互通。

## 2. 先定义跨进程要表达的对象

修改 `server/proto/status.proto`，在现有 `StatusService` 中增加 3 个方法：

```proto
rpc RenewSession(SessionRequest) returns (SessionReply);
rpc RemoveSession(SessionRequest) returns (SessionReply);
rpc GetUserSessions(SessionRequest) returns (SessionLocationsReply);
```

`SessionRequest` 包含 `int64 user_id`、`string instance_id` 和 `string session_id`。登记和注销必须提供全部字段，精确描述“哪个用户在什么实例上的哪个连接”；查询只读取 `user_id`，另外两个字段不需要填写。复用一个请求类型是当前范围内的简单选择，不需要为每个操作再增加一组字段几乎相同的消息。

`SessionLocation` 只包含 `instance_id` 和 `session_id`；`SessionLocationsReply` 的 `repeated SessionLocation sessions` 表示用户的全部有效位置。不能只返回一个实例，因为当前系统允许同账号多连接，也允许这些连接分布在不同 ChatServer。

登记和注销返回空消息 `SessionReply`。它们的结果由 gRPC 状态表达：成功意味着 Redis 操作已经完成，不需要再查一次全量位置来填响应。只有 `GetUserSessions` 才返回位置集合。成功且集合为空表示离线；RPC 失败表示目录查询不可用，调用方不能把它解释为离线。

这些方法是原服务上的新增方法，已有节点方法和字段编号保持原样，所以旧节点客户端仍能调用新版 StatusServer。修改 proto 后，CMake 的生成命令重新执行，得到对应的消息类和虚函数声明；这些生成文件保留在 `.work`，不作为手写源码提交。

## 3. 再用普通 C++ 类型表达目录结果

新增 `server/StatusServer/include/SessionDirectory.h`，定义 `SessionPosition`：

```cpp
struct SessionPosition {
    std::string instance_id;
    std::string session_id;
};
```

这是目录内部的值类型，不拥有网络连接，也不引用 ChatServer 的 Session 对象。对外 protobuf 已在 `uuchat::status` 命名空间生成 `SessionLocation` 类，因此内部结构使用 `SessionPosition`，避免同名冲突；两者在 RPC 边界转换，Redis 目录本身不依赖生成的消息类。

`SessionDirectory` 只有 `renew(user_id, location)`、`remove(user_id, location)` 和 `find(user_id)` 这 3 个业务入口，持有自己的 `sw::redis::Redis redis_`，并将租约常量设为 15 秒。它没有续租定时器和本地 Session 表：StatusServer 负责保存租约，真正知道 TCP 连接是否还活着的 ChatServer 才负责持续续租。如果 StatusServer 自动替所有登记过的连接续租，ChatServer 崩溃后记录反而永远不会失效。

构造函数通过 `redis_options()` 设置本机 `127.0.0.1:6379`，连接和命令超时各为 500 毫秒，然后 `ping()`。构造失败由 main 的程序边界处理，服务不会在 Redis 目录不可用时宣布启动成功。它与 `NodeDirectory` 各自拥有 Redis 客户端，但写入的是同一个 Redis 服务。

## 4. 保留数据格式，再把租约操作移入目录类

新增 `server/StatusServer/src/SessionDirectory.cpp`。辅助函数 `user_key(user_id)` 生成原有键名，`member(location)` 生成原有集合成员：

```text
key：uuchat:presence:user:10002
ZSET member：实例 UUID:Session UUID
ZSET score：该连接的租约截止时间，单位为 Redis 服务端毫秒
```

实例 ID 和 Session ID 都不允许含有 `:`，因此查询能按第一个冒号拆回两部分。当前 UUID 本来就满足这一约束；RPC 边界只检查正用户 ID、ID 非空及分隔符约束，没有再增加一套 UUID 语法解析。目录方法接收的是已经通过这一检查的数据。

### 4.1 renew：只刷新这条连接

`renew()` 先通过 `redis_time_ms()` 读取 Redis `TIME`，将返回的秒和微秒换成毫秒字符串，再把时间、成员和 15000 毫秒租期传给 Lua：

```lua
local now = tonumber(ARGV[3])
redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', now)
redis.call('ZADD', KEYS[1], now + tonumber(ARGV[2]), ARGV[1])
redis.call('PEXPIRE', KEYS[1], ARGV[2])
return 1
```

执行顺序是先删除该用户已经过期的位置，再写入本次完整成员的新截止时间，最后刷新集合键的 TTL。相同成员再次 `ZADD` 会更新 score，不会增加重复连接，因此首次登记与周期续租共用此入口。

每条连接的有效性由自己的 score 决定，整键 TTL 只在无人续租后回收集合。例如 A、B 两条连接属于同一用户，B 继续续租会延长整键 TTL，但查询仍会按 A 自己的 score 删除 A，不会因为集合还存在就把 A 当作在线。

清理、写入和刷新 TTL 在一段 Lua 中完成，其他 Redis 命令不能插在脚本内部。`TIME` 仍然是前置的独立命令，因为本机 Redis 3.0 不允许该写脚本直接调用 `TIME`；这里沿用既有实现，不宣称取时和写入是同一个原子操作。

### 4.2 remove：删除完整成员

`remove()` 直接执行：

```cpp
redis_.zrem(user_key(user_id), member(location));
```

Redis 只删除 `instance_id:session_id` 完全匹配的成员，没有按用户删除整键，也没有按实例批量删除。同账号的其他窗口和其他节点连接都继续保留；目标已经不存在时，`ZREM` 也正常完成，所以重复注销是成功结果。

### 4.3 find：先删过期项，再读取有效位置

`find()` 同样先读取 Redis 毫秒时间，再执行一段 Lua，在清除 `score <= now` 的成员后用 `ZRANGE` 读出剩余成员。两步放在同一脚本里，使读取期间不会夹入另一条续租命令。

返回的 `vector<string>` 仍是 Redis 格式。函数为结果 `vector<SessionPosition>` 预留空间，逐个查找 `:`，用前半部分构造实例 ID、后半部分构造 Session ID，再将普通值对象返回给调用方。没有有效成员时返回空 vector。目录层不捕获 Redis 异常，因为这里无法决定 RPC 如何表达失败，异常交给下一层的 RPC 边界转换。

## 5. 把目录接入现有 RPC 服务

原 `StatusServiceImpl` 构造函数只借用一个 `NodeDirectory& directory_`。修改 `server/StatusServer/include/StatusService.h` 和 `src/StatusService.cpp` 后，构造改为借用两个目录：

```cpp
StatusServiceImpl(NodeDirectory& nodes, SessionDirectory& sessions);

NodeDirectory& nodes_;
SessionDirectory& sessions_;
```

原来的 3 个节点方法只把调用成员从 `directory_` 改成 `nodes_`，节点业务规则不变。新增的 3 个 Session 方法访问 `sessions_`，服务类成为两个目录共同的 RPC 入口，而不是把 Session 存储逻辑塞进节点目录。

调用 `RenewSession` 时，先在函数栈上构造 `user_id` 和 `SessionPosition`，交给 `read_session()` 检查请求并赋值。失败立即返回 `INVALID_ARGUMENT`，Redis 不接触无效请求；成功后执行 `sessions_.renew()`，写入完成才返回 `grpc::Status::OK`。`RemoveSession` 采用相同入口检查，接着执行 `sessions_.remove()`。本次响应没有额外业务字段，也没有写入后的冗余查询。

`GetUserSessions` 只要求正数用户 ID，直接调用 `sessions_.find(request->user_id())`，再由 `write_sessions()` 遍历结果。每次 `reply.add_sessions()` 在 protobuf 响应中追加一项，然后复制 `instance_id/session_id`。循环结束后返回成功；空 vector 自然形成空重复字段，不需要单独的“没有在线用户”错误分支。

这 3 个 RPC 都只在边界捕获 `sw::redis::Error`，转换成 `UNAVAILABLE`。因此调用方能区分以下状态：

| RPC 状态 | 查询结果 | 含义 |
|---|---|---|
| `OK` | 非空 | 当前有尚未过期的连接位置 |
| `OK` | 空 | 当前没有有效连接位置 |
| `UNAVAILABLE` | 不作为有效结果使用 | 本次目录访问失败，在线状态未知 |
| `INVALID_ARGUMENT` | 不作为有效结果使用 | 请求身份字段不满足接口要求 |

这里沿用在线状态协议已有的语义：未来客户端接入时，目录失败仍应映射为未知状态，而非误报用户离线。

## 6. main 怎样保证生命周期与线程安全

修改 `server/StatusServer/src/main.cpp`，在构造 RPC 服务之前，依次构造 `NodeDirectory directory` 和 `SessionDirectory session_directory`，再传给 `StatusServiceImpl service(directory, session_directory)`。服务只保存引用，两个目录由 main 栈持有，没有为同步 RPC 额外使用 `shared_ptr`。

gRPC 继续由自己的工作线程处理同步 RPC，main 的 Asio `io_context` 仍只等待退出信号；本次没有引入新的 Asio worker 或 strand。RPC 方法的请求、位置和结果都在各自调用栈内，目录没有共享的普通 C++ 在线表。redis++ 的 Redis 客户端使用内部连接池同步借还连接，本机默认池容量为 1，因此同目录命令可能等待连接，但不会由多个 RPC 同时直接操作一条裸连接。涉及多个 Redis 操作的数据变化由 Lua 脚本保持原子性，不需要为目录再加业务互斥锁。

收到退出信号后，既有逻辑调用 gRPC `Shutdown()`，随后 `Wait()` 等待处理结束，之后才离开作用域销毁目录。这样未完成的 RPC 不会访问已销毁的 `sessions_` 引用。`SessionDirectory` 没有后台续租任务，不存在析构后定时器继续访问自身的问题。

最后在 `server/StatusServer/CMakeLists.txt` 的 executable 源码列表增加 `src/SessionDirectory.cpp`；proto 仍走现有生成规则，不额外引入库或构建系统。可继续使用现有 MSVC 构建目录：

```powershell
cmake --build .work/build/StatusServer --config Release --target StatusServer --parallel 4
.work/build/StatusServer/Release/StatusServer.exe 127.0.0.1:50052
```

## 7. 串起登记、查询与注销

以用户 10002 在节点 A、B 都有连接为例，调用方分别发送 `{10002, A, s1}` 和 `{10002, B, s2}`。gRPC 解析请求，服务检查字段，目录把 `A:s1` 和 `B:s2` 写到同一个用户 ZSET，各带自己的截止时间。随后查询用户 10002，目录清掉过期项并返回两个 `SessionPosition`，服务把它们填入 `SessionLocationsReply`。

若注销 A 的 s1，服务验证完整身份后只删除 `A:s1`；B 的 s2 仍可被查询到。若 A 异常退出、没有注销，A 的租约到期后也会从有效查询中消失。StatusServer 自己不持有 TCP Session，不发送聊天正文，也不替 ChatServer 判断连接活动；它只维护调用方报告的位置及其有效期。

节点租约与 Session 租约仍分别维护。本次查询只检查 Session 自身租约，没有再联查节点租约；返回位置也不等于网络路径或目标 ChatServer 的全部依赖都健康。现有接口尚未添加服务间 TLS 和身份认证，部署范围仍按当前本机开发环境使用。

## 8. 本机验证与本单元边界

2026 年 11 月 27 日，StatusServer 的 MSVC Release 构建通过。使用实际 gRPC 与 Redis 验证了多实例、多 Session 登记、重复续租、精确及重复注销、最后一条连接注销后离线，以及一条连接仍保留时另一条连接按 15 秒独立过期；现有 Redis 格式的双向读写通过。无效身份请求返回 `INVALID_ARGUMENT`，存储访问错误返回 `UNAVAILABLE`，成功的空目录查询返回空位置列表；旧客户端调用原有节点 RPC 也通过。临时目录进程与测试键已清理。

本次没有修改 ChatServer、公共 RPC 客户端 DLL、Qt、消息协议或消息转发。因而目前新接口具备能力，但真实登录连接仍走旧的直接 Redis 路径。下一单元再让 ChatServer 经 `SessionClient` 调用这些接口，并将其本地租约协调对象命名为 `SessionLease`；定向跨服投递继续另作一个目标。
