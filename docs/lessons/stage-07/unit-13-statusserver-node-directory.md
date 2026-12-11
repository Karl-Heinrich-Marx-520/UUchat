# 单元 13：StatusServer 节点目录与租约

本单元新增独立的 StatusServer，完成“登记或续租节点 → 保存 Redis 目录 → 轮询选择有效节点 → 注销或过期退出目录”。这是节点健康的服务端规则，ChatServer 自动登记与续租、GateServer 调用目录仍要在后续单元接入。当前 GateServer 继续使用单元 12 的静态地址列表，用户登录、Token、Qt 和跨服消息广播均沿用现有实现。
```
   外部调用方（GateServer / ChatNode）
              │
              │  gRPC（RenewNode / RemoveNode / GetAvailableNode）
              ▼
    ┌─────────────────────┐
    │   StatusServer      │
    │  ┌───────────────┐  │
    │  │ StatusService │  │  ← gRPC 层：协议、序列化、错误码、并发模型
    │  │  (Service)    │  │
    │  └───────┬───────┘  │
    │          │ 函数调用    │
    │  ┌───────▼───────┐  │
    │  │ NodeDirectory │  │  ← 业务层：租约语义、轮询、原子性
    │  └───────┬───────┘  │
    └──────────┼──────────┘
               │  Redis 命令 + Lua
               ▼
    ┌─────────────────────┐
    │  Redis (本机)        │  ← 状态层：唯一真相源、原子操作、跨实例共享
    └─────────────────────┘

    ┌────────────────────────────────────────────────────────────────┐
    │ 契约层   status.proto                                           │
    │         定义 message 和 service（语言无关的 IDL）                │
    ├────────────────────────────────────────────────────────────────┤
    │ 生成层   protoc + grpc_cpp_plugin                               │
    │         生成 status.pb.{h,cc} + status.grpc.pb.{h,cc}           │
    │         .pb.*     = 消息类的序列化/反序列化                       │
    │         .grpc.pb.*= Service 抽象基类 + Stub 客户端类             │
    ├────────────────────────────────────────────────────────────────┤
    │ 实现层   StatusServiceImpl : public StatusService::Service      │
    │         重写每个 RPC 方法                                       │
    ├────────────────────────────────────────────────────────────────┤
    │ 装配层   ServerBuilder → BuildAndStart → Shutdown → Wait        │
    │         把实现挂到端口上，管理生命周期                            │
    └────────────────────────────────────────────────────────────────┘
```


## 1. 为什么先建立目录

原来 GateServer 的 `config.ini` 保存节点地址，`LogicSystem` 在登录成功后轮询这些地址。配置回答了“有哪些地址”，却没有回答“这个地址对应的进程最近还在运行吗”。如果直接在 GateServer 里再写一套探测，之后 StatusServer 仍要接管地址和状态规则，两处就会重复管理节点。

因此先增加专门的目录服务。StatusServer 接收节点报告、维护租约和选择可用地址；Redis 保存跨进程可读的目录数据。StatusServer 不再保存一张进程内节点表，进程重启后直接读取 Redis 中仍有效的登记。Token 仍由 GateServer 签发，消息正文仍由 ChatServer 处理，StatusServer 也不转发聊天消息。

本单元先实现下面实线中的调用；虚线位置代表后续调用方接入：

```text
ChatServer（后续） ┄ RenewNode / RemoveNode ┄┐
                                         ↓
                                 StatusServiceImpl
                                         ↓
                                    NodeDirectory
                                         ↓
                                       Redis
                                         ↑
GateServer（后续） ┄ GetAvailableNode ┄──────┘
```

这里的“可用”表示节点租约尚未到期。它不证明 MySQL 正常，也不证明客户端一定能访问登记的地址。15 秒租约意味着进程崩溃后存在最多约一个租期的过渡窗口。5 秒周期续租是后续 ChatServer 接入的计划，本单元尚没有自动发送心跳的客户端。

## 2. 先定义跨进程契约

新增 `server/proto/status.proto`，使用包名 `uuchat.status` 隔离验证码、用户注册等已有协议。`NodeRequest` 携带 `instance_id/host/port`，`NodeReply` 返回 `available` 和节点身份、地址。

```protobuf
service StatusService {
  rpc RenewNode(NodeRequest) returns (NodeReply);
  rpc RemoveNode(NodeRequest) returns (NodeReply);
  rpc GetAvailableNode(NodeRequest) returns (NodeReply);
}
```

首次登记和后续续租使用同一个 `RenewNode`：如果记录不存在就创建，存在就刷新地址和截止时间。这样 StatusServer 重启、Redis 中旧登记消失后，调用方仍可直接续租恢复，无需先查询再决定注册还是心跳。`RemoveNode` 只读请求中的实例 ID；`GetAvailableNode` 当前忽略请求字段。

`instance_id` 标识一个运行中的实例，应在该进程生命周期内保持不变。后续 ChatServer 接入会复用 `MessageRelay::instance_id()`，与已有在线 Session 位置中的实例身份一致；进程重启生成新 UUID，因此旧进程迟到的注销不会删除新实例。当前没有引入一个跨重启固定的部署节点 ID，两种身份不能混用。

没有有效节点时，RPC 成功但 `available=false`。Redis 无法访问时，RPC 返回 `UNAVAILABLE`。这两个结果必须分开，否则调用方会把目录故障误判为集群没有节点。登记端口不在 `1–65535`，或缺少实例 ID、host 时，返回 `INVALID_ARGUMENT`。

## 3. 契约之后建立 Redis 数据结构

`server/StatusServer/include/NodeDirectory.h` 新增 `ChatNode`，保存实例 ID、host 和 `uint16_t` 端口。它只是一次请求或一次查询结果的值对象，没有自己的线程、连接或回调。

`NodeDirectory` 拥有一个 `sw::redis::Redis` 客户端，对外提供 `renew()`、`remove()` 和 `get_available()`。构造函数使用 `127.0.0.1:6379`，连接和命令超时均为 500 毫秒，然后 `ping()`；Redis 不可用时直接让启动失败。这里没有借用 TokenStore，也没有改变现有在线 Session 登记器。

节点目录使用 3 个 Redis 键：

| 键 | 类型 | 内容与作用 |
|---|---|---|
| `uuchat:status:nodes:lease` | ZSET | member 为实例 ID，score 为租约截止毫秒时间 |
| `uuchat:status:nodes:address` | HASH | field 为实例 ID，value 为包含 host、port 的 JSON |
| `uuchat:status:nodes:round_robin` | STRING 计数器 | 每次成功选择节点递增，用余数计算轮询位置 |

ZSET 能按截止时间一次找出全部过期成员，HASH 能按实例 ID 读取地址，两者配合才能既按时间清理又返回连接信息。地址使用 JSON，避免额外设计 host、port 的字符串分隔规则；它只在目录的写入和读取边界转换，不增加类型映射宏或转换层。

这里的过期是目录操作触发的清理，不是每个节点拥有独立的 Redis TTL 键。没有请求也没有续租时，旧记录可能暂时留在 Redis；下次续租或分配都会清理，过期节点不会因为记录仍存在就继续被分配。轮询计数器独立保留，不影响租约有效性。

## 4. 登记和续租怎样改变状态

`src/NodeDirectory.cpp` 的 `renew()` 先构造地址 JSON，再读取 Redis 时钟，最后执行 Lua 脚本：

```cpp
const auto address = nlohmann::json{{"host", node.host}, {"port", node.port}}.dump();
redis_.eval<long long>(script, {kLeaseKey, kAddressKey},
    {node.instance_id, address, redis_time_ms(), lease_milliseconds});
```

实际代码把 `kLease` 转为毫秒字符串传入；`KEYS` 是租约集合和地址表，`ARGV` 依次是实例 ID、地址 JSON、当前毫秒和租期毫秒。`redis_time_ms()` 发送 Redis `TIME`，把返回的秒、微秒转换为毫秒，避免采用各 ChatServer 自己的墙上时钟。

本机 Redis 3.0 不允许在写入 Lua 脚本里读取 `TIME`，所以时间先通过独立命令采样，再交给脚本。它不是与写入完全同一时刻的时钟读数；本单元没有引入额外的时钟同步机制。

脚本执行顺序是：先用 `ZRANGEBYSCORE ... '-inf' now` 找到截止时间小于等于 now 的实例，逐个从 HASH 删除地址，再从 ZSET 删除这些实例，最后为当前实例执行：

```lua
redis.call('ZADD', KEYS[1], now + tonumber(ARGV[4]), ARGV[1])
redis.call('HSET', KEYS[2], ARGV[1], ARGV[2])
```

例如 A 原截止时间为 10000，本次采样时间为 8000，租期为 15000 毫秒，则 A 的 score 更新为 23000。ZSET 的 member 不变，所以这是同一个实例的续租；HASH 地址也随本次报告更新。首次登记则同时创建 member 和地址。

清理、更新租约和更新地址处于一次 Lua 执行中，其他目录操作不能穿插进去看到“有租约、没有地址”的中间状态。这里保证的是脚本内操作原子执行，不把 Lua 当成能够自动回滚命令错误的数据库事务。

## 5. 注销与分配建立在同一份状态上

`remove(instance_id)` 使用一个简短 Lua 脚本同时执行 `ZREM` 和 `HDEL`。只删除传入实例，不按 host 删除，也不影响同一机器的其他端口。两步放在同一个脚本中，是为了避免另一条续租插在两次删除之间，导致租约存在但地址被删除。重复注销不存在的实例也是正常成功。

`get_available()` 先读取 Redis 时间，再执行分配脚本。脚本先按与续租相同的规则删除过期租约和地址，然后取有效节点列表。列表为空就返回空数组，C++ 将其转换为 `std::nullopt`。

有效节点存在时，先 `table.sort(nodes)` 按实例 ID 排序，再递增轮询计数器并选择下标：

```lua
local index = (redis.call('INCR', KEYS[3]) - 1) % #nodes + 1
local instance_id = nodes[index]
return {instance_id, redis.call('HGET', KEYS[2], instance_id)}
```

为什么还要排序？`ZRANGE` 默认按租约截止时间排序，续租会改变 score。如果直接按这个顺序轮询，两个节点的先后可能随着心跳变化。按实例 ID 排序后，同一组有效节点的顺序固定，轮询计数器才能稳定选择。节点集合变化时从当前余数位置继续，不维护旧列表游标，也不按连接数分配。

C++ 收到实例 ID 和地址 JSON 后，解析 host、port 并构造 `ChatNode`，再包装进 `optional` 返回。地址由本服务写入，本单元假设目录键不被其他程序手动改坏；没有为了理论上的损坏再加多层数据恢复逻辑。

## 6. RPC 服务把存储能力变为远程接口

`include/StatusService.h` 的 `StatusServiceImpl` 继承生成的 `StatusService::Service`。生成类已经占用 `StatusService` 名称，所以手写实现使用 `Impl` 后缀；它只借用 `NodeDirectory&`，不再次拥有连接和节点表。

收到续租请求后，gRPC worker 调用 `StatusServiceImpl::RenewNode()`，它依次通过 `read_node()` 检查必要字段、构造 `ChatNode`、调用 `directory_.renew()`，再用 `write_node()` 填充响应。`read_node()` 也负责把 protobuf 的 `uint32` 端口转换为 `uint16_t`；`write_node()` 集中填充 `available=true` 和节点地址，续租和查询共用这段相同的响应填充。

注销入口只要求实例 ID；查询入口把目录返回的 `optional` 转成 `available`。每个 RPC 在能够转换错误的边界捕获 `sw::redis::Error`，返回 `UNAVAILABLE`，目录层不重复捕获，也不把失败改成空列表。

gRPC 同步服务可以同时执行多个 RPC。这里的 `NodeDirectory` 没有可变的本地节点表和轮询下标，Redis++ 客户端通过内部连接池管理命令连接，当前默认池大小为 1。多条 RPC 可以等待同一连接，具体状态变化仍由 Redis Lua 原子排序；不把一条底层 socket 交给多个线程同时读写。本单元追求规则清楚，尚未调整连接池容量或验证吞吐。

## 7. main 怎样控制对象和线程生命周期

`src/main.cpp` 先构造 `NodeDirectory`，确认 Redis 可访问；再构造借用目录的 `StatusServiceImpl`。`grpc::ServerBuilder` 绑定地址、注册服务，然后 `BuildAndStart()` 创建并启动 gRPC server；监听失败就结束程序，默认地址为 `127.0.0.1:50052`。

gRPC 自己管理处理 RPC 的线程。main 中另建的 Asio `io_context` 只等待 `SIGINT/SIGTERM`，不处理节点业务，也不为 Redis 增加逻辑池。信号到来时调用带 1 秒截止时间的 `server->Shutdown()`，停止 RPC 服务；`io_context.run()` 返回后再调用 `server->Wait()`，等 RPC 收尾。

局部变量逆序析构，gRPC server 先于 service 和 directory 释放，因此在途 RPC 不会借用已经销毁的目录。这里没有 `detach`，也没有额外的单例。当前本机自动验收使用强制终止模拟进程重启，未将 Ctrl+C 优雅退出列为已验证结论。

## 8. 独立 MSVC 工程与启动

`server/StatusServer/CMakeLists.txt` 检查 MSVC、开启 C++20 和 `/utf-8`，使用现有 MSVC `protoc` 和 `grpc_cpp_plugin` 从 `status.proto` 生成 C++ 源码。生成文件放在 `.work/generated/StatusServer`，Release 库来自已有 gRPC 构建；Redis++、spdlog 和 JSON 复用 vcpkg，Boost 复用现有 1.91.0 头文件。构建后复制 Redis++ 和 hiredis 运行时 DLL。

GateServer 现有 DLL 隔离是为 MySQL/OpenSSL 与静态 gRPC 的 BoringSSL 符号冲突服务的。当前独立 StatusServer 没有 MySQL/OpenSSL 调用，不额外建立隔离 DLL；后续向 ChatServer 接入 gRPC 客户端时再复用隔离原则。

项目根目录执行：

```powershell
cmake -S server/StatusServer -B .work/build/StatusServer -G "Visual Studio 18 2026" -A x64
cmake --build .work/build/StatusServer --config Release --parallel 4
.\.work\build\StatusServer\Release\StatusServer.exe
```

启动前保证 Redis 运行；不需要 MySQL 密码或验证码服务。也可传入第 1 个参数指定监听地址，例如 `127.0.0.1:55053`。目前没有 TLS 和服务间身份认证，按本机开发环境使用。

## 9. 串起完整流程与实际边界

本单元形成的执行顺序是：远程请求到达 gRPC worker → 服务实现校验登记字段 → NodeDirectory 取得 Redis 时钟并执行 Lua → Redis 更新租约与地址 → 服务实现返回 protobuf。查询时则先清过期节点，再轮询读取有效地址；停机可精确注销，失联靠租约退出有效集合。

2026 年 11 月 25 日实际通过 MSVC 19.50.35730.0、Visual Studio 18 2026 x64 Release 构建；真实 gRPC 验证通过双节点轮询、无效端口拒绝、StatusServer 重启保留有效登记、续租 A 而停止续租 B 后只分配 A、注销及重复注销、空目录返回。构建保留已有 gRPC 第三方头文件弃用警告。临时调用方和验证产物均在 `.work`，验收结束已清理本轮节点登记并结束临时服务进程。

当前改变的是新增目录服务及其状态规则，现有 ChatServer、GateServer、Qt 的对象关系和执行线程未改。下一单元再让 ChatServer 在启动时登记、每 5 秒续租、退出时注销，复用当前进程 UUID；之后 GateServer 才改从 StatusServer 获取有效节点。用户在线位置目录的迁移和按目标实例频道投递再分别推进，不把它们写成当前能力。
