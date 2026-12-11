# 单元 17：ChatServer 通过 StatusServer 管理 Session 位置

本单元在单元 16 的 StatusServer Session 目录上接入 ChatServer：公共 `UuchatStatusRpc.dll` 新增 `SessionClient`，ChatServer 将原 `OnlineSessionRegistry` 改名为 `SessionLease`，把在线位置访问从直接操作 Redis 改为 gRPC。用户于 2026 年 11 月 27 日验收单元 16 后开始本单元；当前实现与真实双节点验证已完成，等待用户验收。

本单元只迁移位置登记、续租、注销和查询。消息仍由原 Redis Pub/Sub 广播，投递目标解析和定向跨服消息不在这里实现。

## 1. 改造前的边界和需要保留的行为

单元 16 结束时存在两条并行实现：StatusServer 的 `SessionDirectory` 能操作在线位置，但 ChatServer 的 `OnlineSessionRegistry` 仍然直连 Redis。后者同时承担本机协调和分布式存储两类职责：拥有单线程 worker、5 秒 timer、本机续租清单，也拥有 Redis 客户端、Redis 键格式、Lua 脚本、取 Redis 时间和集合读写。若只给它换一个类名，ChatServer 仍然直接依赖 Redis，StatusServer 的接口也没有进入实际运行路径。

本次把职责拆到已存在的两个边界：

```text
ChatServer
  Server strand：只操作本地 Session 所有权表和在线索引
  SessionLease worker：定时器、本机登记清单、串行 RPC 调用
  SessionClient：gRPC 请求和普通 C++ 响应转换
                    ↓
              StatusServer
  SessionDirectory：Redis 键、Lua 租约、有效位置查询
```

需要保持的运行行为包括：认证在目录登记成功后才回复成功；登记失败不得绑定在线身份；停服或断开时只注销该 Session；查询错误返回未知而非离线；目录短暂故障时保留本机续租清单并在后续周期重试。为维持这些约束，gRPC 同步调用不能放在 I/O worker 或 Server strand 上执行。

## 2. 先扩展公共 RPC DLL

### 2.1 `SessionClient.h` 的值类型和所有权

新增 `server/common/status/SessionClient.h`，定义：

```cpp
struct SessionLocation {
    std::string instance_id;
    std::string session_id;
};
```

这与 ChatServer 之前的 `OnlineSessionLocation` 表达同一数据，但它现在属于公共 RPC 接口。`SessionClient` 提供 `renew(user_id, location)`、`remove(user_id, location)` 和 `find(user_id)`；对外只出现标准库字符串、整数和 vector，不把 `SessionRequest`、stub 或 gRPC 头文件带进 ChatServer。

对象内部继续使用 Pimpl：公共头只声明 `Impl` 和 `unique_ptr<Impl>`，析构在 `SessionClient.cpp` 定义。具体 stub 在 DLL 编译边界内创建和销毁，ChatServer 可调用 RPC，同时不直接链接 gRPC/BoringSSL。该模块由 `server/common/status/CMakeLists.txt` 和 GateServer 共用，因此 GateServer 重新构建时也会重新构建同一个 DLL；它的既有 `StatusClient` 行为没有改变。

### 2.2 每个同步 RPC 的完整来回

`SessionClient.cpp` 的 `Impl` 持有 `StatusService::Stub`。构造函数只创建 channel 和 stub，不主动查询。对于每个操作，客户端在栈上生成请求、`ClientContext` 和响应对象，设置最多 1 秒的截止时间，然后同步调用 stub：

```cpp
const auto result = impl_->stub->RenewSession(&context, request, &reply);
if (!result.ok()) throw std::runtime_error(...);
```

`renew()` 把用户、实例和 Session ID 全部写入 `SessionRequest`；`remove()` 使用相同身份精确指定要删的位置；两者的 `SessionReply` 为空，成功只由 `grpc::Status` 表达。`find()` 只设置用户 ID，调用 `GetUserSessions`，再把每个 protobuf `SessionLocation` 复制成普通 C++ `rpc::SessionLocation`。RPC 错误抛出异常；成功空 vector 才表示无有效位置。

客户端不负责线程切换、自动重试或隐藏错误。它是一个同步 gRPC 封装，调用方负责将它放到合适的执行器，并定义失败对认证或在线状态的影响。每个 `SessionLease` 只在其单线程 worker 中调用同一个客户端，因此成员访问有清晰的串行边界。

最后将两个新文件加入 `UuchatStatusRpc` 的源列表。proto 已在单元 16 更新，公共工程生成的代码包含这些 RPC，不需要 StatusServer 与 ChatServer 各自维护不同的契约。

## 3. 用 SessionLease 替换直接访问 Redis 的登记器

### 3.1 头文件显示职责变化

删除旧的 `server/ChatServer/include/OnlineSessionRegistry.h`，新增 `SessionLease.h`。`SessionLease` 持有：

- 进程实例 ID，用于构造 `{instance_id, session_id}` 位置；
- 一个单线程 `thread_pool` 和运行于该池的 5 秒 `steady_timer`；
- `rpc::SessionClient`；
- 仅由 worker 访问的 `local_sessions_`，用于周期续租和退出注销；
- `stopping_`，同样只由 worker 访问。

删除 Redis 头文件和 Redis 客户端成员。类不再知道 `uuchat:presence:user:<id>`、ZSET、score、Lua 或 Redis 时钟；这些实现现在只存在于 StatusServer 的 `SessionDirectory`。`OnlineSessionLocations` 继续是 `optional<vector<...>>`，只是 vector 元素改为公共 `rpc::SessionLocation`：`nullopt` 仍表示查询失败，空 vector 仍表示查询成功但离线。

旧构造函数只接收 instance ID，因为 Redis 地址写在类内部。新构造函数接收 StatusServer 地址和实例 ID，并在 `Server` 中从同一份 `status_address` 配置传给 `NodeLease` 与 `SessionLease`。构造 `SessionClient` 不发 RPC；StatusServer 的可用性仍在启动节点登记的 `NodeLease::start()` 得到验证，不额外增加启动空查询。

### 3.2 add：RPC 成功之后才承认本地租约

`SessionLease::add()` 从任意调用线程把任务 post 到自己的 worker。worker 先执行：

```cpp
client_.renew(user_id, {instance_id_, session_id});
local_sessions_.emplace(session_id, user_id);
```

只有 RPC 成功后才加入本机续租清单并将 `added` 设为 true。若 StatusServer 不可用或登记失败，异常在登记边界捕获，日志记录原因，回调收到 false。回调仍在 lease worker 上执行，不接触 Session；`Server` 的调用点持有 I/O work guard，再 post 回 Server strand。

随后 `Server::register_online_session()` 复查 Session 是否仍在 `sessions_` 且 acceptor 仍打开。若连接在 RPC 等待期间断开，Server 不建立 `online_sessions_` 索引，并提交一次精确 `remove()`，防止远端已写入但响应与断开交错后留下多余位置。只有远端位置和本地索引都存在时，回调才允许 Session 发认证成功帧。`Session.cpp` 的认证主流程没有改变，这次只把注释里的存储对象改为“目录租约”。

### 3.3 remove：停止本地续租并精确注销

Session 停止时，原 `Server::remove_session()` 仍在 Server strand 移除状态订阅、在线多重索引和 Session 所有权。它把 `{user_id, session_id}` 交给 `SessionLease::remove()`。worker 先从 `local_sessions_` 擦除 Session ID，再调用目录 RPC 删除 `{user_id, instance_id_, session_id}`。

先移出续租清单很关键：即使远端注销失败，下一次 5 秒周期也不会重新登记已断开的连接，剩余的 Redis 租约将在 15 秒后自然失效。其余连接使用不同成员，不受影响。状态服务停机时注销失败在本边界记录并结束，不向上重复传播；本机的 Server 在线索引仍会正常清理。

### 3.4 find：把错误和离线继续分开

`SessionLease::find()` 把查询排在同一 worker 上执行，调用 `client_.find(user_id)`。成功结果赋给 `optional`，包括合法的空 vector；异常留下默认空 `optional`，并记录故障。随后回调将结果交给 `Server`，Server 再以 work guard 保活 I/O executor 并 post 回 Server strand。

现有在线状态查询和轮询继续只读跨服务目录，而不是用本机 `online_sessions_` 拼结果。`nullopt` 映射到协议中的 `online: null`，空 vector 映射到 `online: false`，非空映射为 true。因此本次只替换底层调用方，不改变 Qt 协议或状态订阅规则。

### 3.5 周期续租与析构

构造 `SessionLease` 后，worker 收到启动 `wait_for_renewal()` 的任务。每次 timer 到期，回调遍历本机清单，对每条 Session 调用一次同步 `RenewSession`；RPC 都在 worker 而非 Session I/O 线程中。一个周期完成后才再次等待 5 秒，避免周期重叠。某次失败会结束本轮剩余遍历，保留整份本机清单，记录错误并进入下一周期重试；目录恢复后仍在本机清单中的连接会重新登记或续租，即使其远端租约已经过期。

析构时把 `stopping_ = true`、取消 timer 和对本机清单逐条调用 `RemoveSession` 放在同一个 worker 任务内，随后 `join()`。timer 的取消回调执行时观察到错误码或 stopping 标志便退出，不再重挂。`join` 确保 worker 不再访问 `this` 后，成员才逆序销毁。RPC 若正阻塞，最多受每次 1 秒 deadline 限制；析构不会在 gRPC DLL 外释放其内部 stub。

## 4. Server 与构建调用点怎样改变

`Server.h` 包含 `SessionLease.h`，成员从 `unique_ptr<OnlineSessionRegistry> online_registry_` 改为 `unique_ptr<SessionLease> session_lease_`。所有 add/remove/find 调用点一并替换，没有改 `sessions_`、`online_sessions_`、presence 订阅索引或它们的 strand 归属。

`Server` 构造时把 `status_address` 传给 `SessionLease` 和 `NodeLease`，二者共享目录地址和 `MessageRelay` 生成的同一个实例 ID，但各自拥有客户端、worker 和 timer。Server 不直接管理 gRPC 对象，也不持有 Session 目录结果缓存。启动日志改为记录 Session 目录地址和续租间隔，因为 ChatServer 本身已不直连 Redis 维护在线位置。

ChatServer 的 CMake target 用 `SessionLease.h/.cpp` 替换旧文件，并继续通过既有公共 status 子工程链接 `UuchatStatusRpc.dll`。`server/common/status/CMakeLists.txt` 将 `SessionClient.cpp` 一并编进 DLL。GateServer 也会重新编译同一 DLL，但它仍只使用 `StatusClient`，没有新增 Session 查询。身份验证、Redis Token、消息 Pub/Sub、MySQL 业务和 TCP 协议均未改动。

完整的认证路径现在是：

```text
Session strand → LogicRouter 校验 Token
  → 认证用户 ID 返回 Session strand
  → Server strand → SessionLease worker
  → SessionClient / 1 秒同步 gRPC → StatusServer SessionDirectory → Redis
  → worker 回调 → Server strand 建本地在线索引
  → Session strand 发送认证成功
```

查询路径同样由 `SessionLease worker → SessionClient → StatusServer → Redis` 执行，响应回到 Server strand。只有 Server strand 读写本地连接索引；只有 SessionLease worker 读写它的 `local_sessions_` 并串行使用 RPC 客户端。

## 5. 构建、验证与已知限制

使用项目既有 Visual Studio 18 2026 x64 构建目录，不使用 MinGW：

```powershell
cmake --build .work/build/ChatServer-mysql-msvc --config Release --target ChatServer --parallel 4
cmake --build .work/build/GateServer-mysql-msvc --config Release --target GateServer --parallel 4
```

启动顺序继续是 Redis、MySQL、StatusServer、ChatServer、GateServer。ChatServer 可选第 3 个参数现在同时指定节点和 Session 目录的 RPC 地址，例如 `ChatServer.exe 14514 2 127.0.0.1:50052`；前两个参数仍为 TCP 端口和逻辑并发数。部署时需复制本次重新生成的 `UuchatStatusRpc.dll` 到 exe 旁，现有构建规则已完成这一动作。

2026 年 11 月 27 日，上述 ChatServer 与 GateServer MSVC Release 构建均通过。真实 MySQL、Redis、StatusServer、GateServer 和两个 ChatServer 的验证确认：同一用户的 TCP Session 可落到不同节点且等到位置登记后才收到 `2012`；在线查询返回 true；StatusServer 中断时现有 watcher 收到 `online: null`，新认证无法登记并失败；恢复 StatusServer 后原连接的租约截止时间继续更新，新连接认证成功；注销一条连接不会删除同用户的其他 Session；两个 ChatServer 正常退出码均为 `0`，其 Session 位置最终为空，worker 收尾完成。测试进程与本轮账号、Token、位置数据已清理，配置已恢复。

本机验证确认实际流程和当前 1 秒 RPC 截止时间下的行为，不构成压力或延迟性能结论。ChatServer 的每个 Session RPC 目前串行经过该实例的一条 `SessionLease` worker；这是为了保持本机清单与续租次序一致，不是可配置的并发查询池。1 秒 deadline 约束单次执行中的 RPC，不包含提交到 worker 后的排队时间；连接或查询较多、目录持续变慢时，续租也可能排队并超过 15 秒有效期。这一吞吐限制尚未做压力验证。注销失败交给租约自然过期；跨服务投递仍是 Redis Pub/Sub 广播，尚未根据查询到的实例位置定向投递。
