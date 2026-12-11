# 单元 14：ChatServer 自动登记、续租与注销节点

本单元把单元 13 的节点目录接到真实 ChatServer：启动时登记当前进程 UUID 与 TCP 地址，首次成功后每轮等待 5 秒续租，正常退出时注销，异常退出后靠 15 秒租约失效。GateServer 本单元继续使用静态列表，尚未根据目录结果选择节点。

## 1. 从已有状态确定改动边界

原有 StatusServer 已能执行 `RenewNode/RemoveNode/GetAvailableNode`，但没有业务进程持续报告；ChatServer 自己只有 `OnlineSessionRegistry`，登记的是用户连接位置。节点租约与 Session 租约的对象不同：前者每个 ChatServer 进程一条，后者每个认证连接一条，不能用“有人在线”代替“服务进程在续租”。

原有 `Server` 拥有 `MessageRelay` 和 `OnlineSessionRegistry`，两者已经使用同一个进程 UUID。本次沿用这个身份，增加由 `Server` 拥有的 `NodeLease`，它通过 `StatusClient` 调用目录服务。原来的用户位置登记、在线状态订阅、消息广播、Session 请求队列和业务资源组均沿用当前实现。

```text
main
 ├─ AsioThreadPool：2 个网络 I/O worker
 ├─ LogicRouter：N 组业务资源
 └─ Server
     ├─ MessageRelay：产生当前进程 UUID，处理通知广播
     ├─ OnlineSessionRegistry：用户 Session 的 Redis 位置租约
     └─ NodeLease：当前进程的节点租约
         ├─ 单线程 worker + steady_timer
         └─ StatusClient（UuchatStatusRpc.dll，Pimpl）
             → gRPC → StatusServer → NodeDirectory → Redis
```

本机现有 ChatServer 使用同步 MySQL，主程序依赖 OpenSSL；现有静态 gRPC 库携带 BoringSSL。因此依赖接入先采用 GateServer 已用过的 DLL 隔离，再在它上面建立续租生命周期。这里只增加独立节点 worker，没有把同步 RPC 放进 Session I/O 或 LogicRouter。

## 2. 先隔离实际的 RPC 调用

新增 `StatusClient.h` 与 `StatusClient.cpp`。单元 15 后它们位于 `server/common/status/`；公共头只公开标准库类型、`rpc::ChatNode`、构造函数和 `renew(node)/remove(instance_id)`，私有成员是 `std::unique_ptr<Impl>`。主程序因此不需要包含 gRPC 和 protobuf 头文件；`Impl` 的定义和析构都留在 DLL 中。

当前公共接口的构造只接收 StatusServer 地址，执行 `CreateChannel()` 并创建 `StatusService::Stub`，不预先发送 RPC。`NodeLease` 持有自身的 `ChatNode`，每次续租时由客户端按值字段构造 protobuf 请求；因此调用通道不再绑定一个固定请求。

`renew()` 每次创建新的 `grpc::ClientContext` 和 `NodeReply`，给 context 设置 1 秒截止时间，然后同步调用：

```cpp
context.set_wait_for_ready(true);
context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(1));
const auto result = impl_->stub->RenewNode(&context, request, &reply);
```

`set_wait_for_ready(true)` 允许通道尚未就绪时在截止时间内等待，服务暂时不可达也不能无限卡住。这里的 `system_clock` 是 gRPC 截止时间接口所需的时钟，不用来计算 Redis 租约。RPC 成功由函数正常返回表达；失败抛出带操作名称的 `runtime_error`，由上一层根据“首次启动、周期续租、退出注销”决定怎么处理。

`remove(instance_id)` 同样使用独立 context 和 1 秒截止时间，调用 `RemoveNode`；请求只包含需要注销的实例 ID。客户端本身不增加重试循环，否则外层 5 秒续租节奏就不再清楚。

构建改动位于 `server/ChatServer/CMakeLists.txt`：复用已有 MSVC `protoc` 与 `grpc_cpp_plugin`，从现有 `server/proto/status.proto` 生成代码，放入 `.work/generated/UuchatStatusRpc`；单元 15 后该生成规则由 `server/common/status/CMakeLists.txt` 统一管理；把生成源码与 `StatusClient.cpp` 编译为 `UuchatStatusRpc SHARED`，使用 `WINDOWS_EXPORT_ALL_SYMBOLS` 生成导出。gRPC 库和相关系统库只链接到这个 DLL，ChatServer 链接 DLL 的导入库；`NodeLease.cpp` 则属于主程序，能直接使用现有 Boost 与 spdlog。

这里复用的是隔离方法，没有修改 GateServer 的验证码 DLL，也没有为 2 个调用额外建立连接池。

## 3. 有了同步客户端，再增加异步生命周期

新增 `include/NodeLease.h` 与 `src/NodeLease.cpp`。`NodeLease` 持有实例 ID 副本、`thread_pool worker_{1}`、绑定该 worker 的 `steady_timer` 和 `StatusClient`。它不保存 `Server&`，也不向 Server 提交完成回调，因此节点 RPC 不会借用 Session 或服务端索引。

成员顺序有实际作用：worker 先于 timer 存在，timer 和 client 在析构前必须停止使用。`NodeLease` 析构函数显式 `stop()` 再 `worker_.join()`，确保队列中的任务和 timer 取消回调执行完毕，随后才允许成员逆序销毁。异步回调捕获 `this`，这里由明确的 join 保证生命周期，不需要再引入 `shared_ptr`。

`stopping_` 和 `registration_attempted_` 只在这个单线程 worker 中访问。前者防止重复停止、阻止续挂；后者记录是否尝试过首次登记，决定退出时是否需要清理。即使 RPC 响应丢失，服务端也可能已经写入租约，所以不能只在“明确收到成功”后才允许注销。

构造函数只装配资源；`start()` 提交首次登记并等待结果：

```cpp
std::promise<void> ready;
auto result = ready.get_future();
boost::asio::post(worker_, [this, ready = std::move(ready)]() mutable {
    // 标记已尝试，执行 renew，启动下一轮 timer，然后完成 promise。
});
result.get();
```

`ready` 移入 lambda，所以 worker 任务独占结果的写入端；`future` 留在启动线程。`mutable` 允许调用 promise 的非 const 成员函数。worker 先设置 `registration_attempted_=true`，再执行 `client_.renew()`；成功后调用 `wait_for_renewal()`，记录日志并 `ready.set_value()`。启动线程的 `get()` 因此只在首次登记成功并挂好 timer 后返回。

首次任务捕获异常后用 `set_exception(std::current_exception())` 送回 future，`result.get()` 在启动线程重新抛出，沿原有 main 的致命错误边界结束启动。它既没有把异常吞掉，也不会在首次失败时继续提供一个未完成节点登记的 ChatServer。对象释放时仍会尝试注销；目录不可用则留下日志，让租约自然过期。

## 4. 周期续租为什么不会重叠

首次登记成功后，`wait_for_renewal()` 执行 `timer_.expires_after(kRenewInterval)` 并注册回调，`kRenewInterval` 是 5 秒。计时到期由节点 worker 执行回调，先检查取消和 `stopping_`，再调用 `client_.renew()`；成功写 debug 日志，失败写 warning，最后再次进入 `wait_for_renewal()`。

顺序是“本轮 RPC 完成 → 等 5 秒 → 下一轮 RPC”，不是按墙上时间每 5 秒无条件增加一个任务。正常快速调用时约每 5 秒刷新一次；失败或慢调用会让间隔包含 RPC 耗时，单次 RPC 等待仍有 1 秒上限。单线程 worker 同时保证 context 中的固定请求只被串行使用，不存在多个续租并发修改通道调用状态的问题。

StatusServer 暂时不可达时，异常在周期回调这一恢复边界捕获，保留本地身份并继续下轮；恢复后的 `RenewNode` 可以直接重新登记。若持续失败直到 15 秒租期结束，目录查询会排除节点。已有 TCP 连接仍使用原来的 I/O worker，它们不会因为节点续租失败被直接关闭。这个租约报告的是进程持续联系目录的能力，没有新增 MySQL 或客户端可达性探测。

## 5. 停止路径怎样防止注销后又续租

`NodeLease::stop()` 不在调用线程操作 timer 或执行 RPC，只把停止任务 `post` 到同一个 worker。任务中按顺序检查 `stopping_`、设为 true、取消 timer，再尝试 `client_.remove()`。重复 stop 任务看到标记后直接返回。

如果停止请求到来时已有同步续租执行，停止任务等它完成，再注销。如果 timer 回调已经准备执行，单线程仍会给这些任务排出一个先后顺序：先执行的续租随后由注销清理；先执行的停止则使后续回调看到取消或 `stopping_` 并返回。无论哪种顺序，都不会在注销完成后又把该节点重新登记。

注销失败只记录 warning，不阻止本地退出，因为服务已经停止续租，记录最终会到期。正常注销是有界的异步尽力清理，不把“调用了 stop”解释为远端已删除；真正析构时 `join()` 等待本 worker 收尾。其他业务的 Session 清理仍由原有路径负责。

## 6. 最后把组件接到 Server 和 main

`Server.h` 前置声明 `NodeLease`，新增最后一个成员 `std::unique_ptr<NodeLease> node_lease_`。它位于 relay 和用户位置登记器之后：构造时先准备原有资源，析构时先回收节点组件。构造函数增加 `status_address`，默认 `127.0.0.1:50052`，Router 仍由 main 拥有和借用。

`Server.cpp` 初始化顺序是：监听器 bind/listen → MessageRelay 建立订阅并生成 UUID → OnlineSessionRegistry 准备 Redis → 创建 NodeLease。后者的参数来自：

```cpp
std::make_unique<NodeLease>(std::move(status_address), relay_->instance_id(),
    acceptor_.local_endpoint().address().to_string(),
    acceptor_.local_endpoint().port())
```

地址直接取实际监听 endpoint，避免配置登记端口与 socket 端口不一致。当前监听地址仍为回环地址，目录因此登记 `127.0.0.1`；本单元可验证同机多进程，还不能据此宣称支持跨机器访问。将来监听通配地址时需要单独确定对客户端公布的地址，不能把 `0.0.0.0` 直接作为连接目标。

进入构造函数正文后，`node_lease_->start()` 完成首次登记；失败会析构已完成构造的成员，NodeLease 在自己的析构中停止并 join。成功后 main 继续 `server.start()`，将 accept 和在线状态轮询排到 Server strand，再启动 I/O worker。登记时监听器已经存在，但 accept 的实际回调仍要等网络 I/O worker 启动；节点登记不是一个证明所有依赖绝对健康的探测。

`Server::stop()` 先提交通知节点 worker 停止，然后沿用原来的 relay 停止、监听器关闭、presence timer 取消和 Session 停止流程。`Server` 析构也补交一次节点 stop，以覆盖未经过正常信号退出的释放路径；多个停止请求在 worker 内幂等。NodeLease 没有向 I/O 提交结果，因而不会让网络 work guard 等待节点回调，析构自己的 join 才是节点任务的最终等待点。

`main.cpp` 保留前 2 个参数“TCP 端口、逻辑并发数”，增加第 3 个参数“StatusServer RPC 地址”，传给 Server。原有 MySQL 密码环境变量、逻辑资源构造顺序、信号处理和 I/O 退出流程继续使用。这也改变了启动依赖：现在必须先启动 StatusServer，再启动 ChatServer。

## 7. 构建、运行和本机结果

在项目根目录用现有 MSVC 工程构建：

```powershell
cmake -S server/ChatServer -B .work/build/ChatServer-mysql-msvc -G "Visual Studio 18 2026" -A x64
cmake --build .work/build/ChatServer-mysql-msvc --config Release --target ChatServer --parallel 4
```

保证 Redis、MySQL 已运行，先在一个终端启动单元 13 的服务，再在其他终端加载原有 `UUCHAT_MYSQL_PASSWORD`，启动 ChatServer：

```powershell
.\.work\build\StatusServer\Release\StatusServer.exe
# 以下两条命令分别在不同终端执行。
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe 14514 2
.\.work\build\ChatServer-mysql-msvc\Release\ChatServer.exe 14515 2
```

如果 StatusServer 使用其他地址，第 3 个参数传入该地址，例如 `ChatServer.exe 14514 2 127.0.0.1:55054`。分发运行目录时要保留新生成的 `UuchatStatusRpc.dll`。单元 14 当时 GateServer 与 Qt 未修改，登录仍按静态列表分配；单元 15 已让 GateServer 查询这份租约目录。

2026 年 11 月 25 日本机 MSVC Release 构建通过；两个真实 ChatServer 的目录 UUID 与既有进程 UUID 一致，实际 RPC 可轮询两节点，租约周期刷新。StatusServer 短暂停止时 TCP 控制帧仍收到响应，恢复后自动续租成功。真实 Ctrl+C 正常退出返回 0 并注销节点；另一节点强制终止后超过租期即被目录排除；目录不可达时首次启动失败。临时验证脚本、日志和结果位于 `.work/stage07-unit14`，未写入业务源码。

到这里可以复述的完整流程是：main 先建业务资源和 Server → Server 取原有 UUID、实际监听地址创建 NodeLease → worker 首次 RPC 登记、future 解除启动等待 → 网络线程开始服务 → 节点 worker 每轮等待 5 秒刷新租约 → stop 在同一 worker 取消 timer 并注销 → 析构 join → 释放 RPC 客户端。下一单元再由 GateServer 使用目录选择有效节点；用户位置目录迁移与定向消息投递仍是后续范围。
