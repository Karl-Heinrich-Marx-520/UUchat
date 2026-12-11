# 单元 15：GateServer 使用 StatusServer 分配节点

本单元把 GateServer 的登录路由从静态 `config.ini` 列表改为查询 StatusServer 的有效 ChatServer 节点。单元 13 的目录服务和单元 14 的 ChatServer 续租现在串成一条实际登录路径。Token 仍由 GateServer 签发，Qt 仍使用登录响应地址连接并执行原 TCP Token 认证；在线 Session 目录和跨服投递保持现状。

## 1. 改造前后的数据流

改造前，`main.cpp` 读取 GateServer 可执行文件旁的 `[ChatServers]`，将地址列表传入 `LogicSystem`；登录成功后 `LogicSystem` 用 `next_chat_server_` 在列表内轮询。列表只代表配置过的地址，ChatServer 退出后配置不会自动改变，所以 GateServer 仍可能把登录结果导向已失效节点。

改造后，ChatServer 启动时已用实例 UUID 向 StatusServer 续租；GateServer 登录认证成功后向同一个 StatusServer 查询一个仍在 15 秒租期内的节点，拿到地址后才签发 Token：

```text
ChatServer → StatusClient.renew(node) → StatusServer → Redis 租约目录

Qt → GateServer 登录
        → MySQL 校验账号密码
        → StatusClient.get_available()
        → Redis 原子清理并轮询有效节点
        → GateServer 签发 Token
        → 返回 user_id / token / chat_server
        → Qt 连接该地址并用原协议认证
```

`StatusClient` 是两个进程各自拥有的普通客户端对象，不是跨进程共享对象。它们复用公共 C++ 实现、protobuf 契约和 DLL 隔离方法，节点状态仍通过 StatusServer/Redis 共享。GateServer 只接触 `rpc::ChatNode` 等普通 C++ 类型，不接触生成的 gRPC 类型。

## 2. 为什么复用 StatusClient，以及接口怎样变化

单元 14 的 `StatusClient` 已经封装 StatusServer 地址、gRPC channel、Stub、1 秒调用截止时间和错误转换。若 GateServer 自己再建一套 Stub，会重复 RPC 处理代码和 gRPC 依赖。原客户端还在 ChatServer 私有目录，构造时绑定固定节点请求，职责不能被 GateServer 直接复用。

因此将文件移到 `server/common/status/` 并把命名空间设为 `uuchat::rpc`。`StatusClient` 构造只接收 StatusServer 地址；它不再持有某个节点身份。新增 `rpc::ChatNode` 作为不含 protobuf 的值对象，字段是 `instance_id/host/port`。接口变为：

```cpp
void renew(const ChatNode& node);
void remove(const std::string& instance_id);
std::optional<ChatNode> get_available();
```

ChatServer 的 `NodeLease` 持有本机 `ChatNode`，调用 `renew(node_)`；GateServer 只需构造一个通道客户端，调用 `get_available()`。这让身份归属于实际需要身份的业务对象，而非 gRPC 通道本身。`get_available()` 用空 `optional` 表示“RPC 正常但当前目录没有节点”，RPC 错误则抛异常，两种状态不会混淆。

具体 RPC 仍在公共 `StatusClient.cpp` 内生成 `NodeRequest`、创建每次调用独立的 `ClientContext`、设置 1 秒截止时间和调用 stub。`GetAvailableNode` 成功且 `available=false` 时返回空值；有效时将响应复制成普通 `ChatNode`。`RenewNode` 将调用方传入的节点字段序列化，`RemoveNode` 只发送实例 ID。protobuf 生成头和 gRPC 库依然完全留在 DLL 内。

## 3. 把 DLL 隔离变成共享工程边界

新增 `server/common/status/CMakeLists.txt`，从共同的 `server/proto/status.proto` 生成客户端所需 C++ 文件，并将 `StatusClient.cpp` 和生成代码编译到 `UuchatStatusRpc.dll`。C++ 主程序通过 `StatusClient.h` 的 Pimpl 访问接口，链接 DLL 导入库即可。

GateServer 主程序已链接同步 MySQL/OpenSSL。现有 gRPC 静态库携带 BoringSSL，直接把它链接到 GateServer 会重新引入既有 SSL 符号冲突风险。因此公共工程将 gRPC 静态库链接在 DLL 中；DLL 不把 protobuf、SSL 或 gRPC 类型暴露到公共头。`uuchat_link_status(target)` 负责链接导入库并把 DLL 复制到目标 exe 旁。

ChatServer 的 CMake 删除原本私有的 `ChatStatusRpc` 构建块，改为 `add_subdirectory(../common/status status)` 和 `uuchat_link_status(ChatServer)`。GateServer 用同样两行接入。这样不是两个客户端共享一个进程对象，而是两个独立进程从同一份源码构建出相同的 RPC 边界。

## 4. 登录分配改变了什么

GateServer 的 `LogicSystem` 删除 `ChatServerEndpoint`、静态 vector 和轮询下标，新增 `rpc::StatusClient status_client_`。构造函数从 main 接收目录地址，创建 Stub；连接仍按 gRPC 的按需建立模式工作，构造时不预先发查询。

`handle_login()` 的前两步仍然是解析输入和执行账号密码校验，密码错误仍返回原有 `401/1010`。之后现在先查询节点：

```cpp
std::optional<rpc::ChatNode> chat_server;
try {
    chat_server = status_client_.get_available();
} catch (const std::exception& error) {
    // 记录 RPC 故障并返回 503/1011
}
if (!chat_server) {
    // 返回 503/1011：没有可用节点
}
```

两条失败路径都在 `tokens_.issue()` 之前返回，所以节点目录不可用或为空时，不会签发一个客户端无法使用的 Token。两者对客户端都映射为 HTTP 503 和业务码 `1011`，响应消息区分目录故障和没有可用 ChatServer；机器日志保留 gRPC 错误。

节点查到之后，GateServer 才执行原 Token Redis 写入。Token 签发失败仍走原 `1004` 存储故障响应；成功后把 `chat_server.host/port` 放入原 JSON 字段。Qt 的 `LoginDialog` 已读取这个对象，并将地址传给 `ChatConnection::start()`，所以无需改客户端接口或 UI。

这里删除了“没有配置节点时登录不返回 `chat_server` 并由 Qt 使用旧地址回退”的路径。现在登录成功必定带有效目录节点；如果目录里没有节点，登录本身失败。

## 5. 配置与同步执行代价

GateServer 的 `main.cpp` 删除静态列表读取函数，改为从 exe 旁的 `config.ini` 读取 `[StatusServer] address`，缺省时使用 `127.0.0.1:50052`。该地址是目录服务 gRPC 地址，不是 ChatServer 客户端 TCP 地址。GateServer CMake 继续把配置复制到 exe 旁。`server/GateServer/config.ini` 删除 `[ChatServers]` 节点表，只留下目录地址。

GateServer 目前由单线程 Asio 处理 HTTP 回调，账号查询和 Token Redis 操作也都是同步调用。本单元在登录回调中同步调用 `GetAvailableNode`，最多等待 1 秒。若 StatusServer 不可达，这个等待会暂时阻塞 GateServer 唯一 I/O 线程，其他 HTTP 回调也要等待；本机验证的完整失败请求约 1.11 秒。这里接受当前项目规模下的简单同步边界，没有提前新增 gRPC CompletionQueue、线程池和 HTTP 结果回投逻辑。

另一个边界是“节点在查询瞬间有租约”不等于“客户端连接一定成功”：查询返回和客户端 TCP connect 之间，进程仍可能退出或网络路径不可达。客户端目前没有节点故障后自动重试另一地址的功能；若节点在响应后崩溃，本次连接仍会失败。节点租约只缩短已知故障节点继续分配的窗口。

## 6. 构建、启动和本机验证

服务端必须用 MSVC 构建，使用项目现有目录：

```powershell
cmake -S server/GateServer -B .work/build/GateServer-mysql-msvc -G "Visual Studio 18 2026" -A x64
cmake --build .work/build/GateServer-mysql-msvc --config Release --target GateServer --parallel 4
cmake -S server/ChatServer -B .work/build/ChatServer-mysql-msvc -G "Visual Studio 18 2026" -A x64
cmake --build .work/build/ChatServer-mysql-msvc --config Release --target ChatServer --parallel 4
```

启动顺序是 Redis、MySQL、StatusServer、ChatServer、GateServer、Qt。GateServer 可执行文件旁的配置使用 `[StatusServer] address=127.0.0.1:50052`。ChatServer 的命令行参数仍是端口、逻辑并发数和可选 StatusServer 地址；GateServer HTTP 端口仍是第 1 个参数。目录服务必须先登记至少一个 ChatServer，才会接受成功登录。

2026 年 11 月 26 日，GateServer 和 ChatServer MSVC Release 均构建通过。真实 RPC、MySQL、Redis、HTTP 登录及 TCP 认证验证通过：空目录返回 `503/1011`；两个真实节点轮询分配且两次 TCP Token 认证成功；正常停掉一个节点后只分配另一个；强制终止最后一个节点并等租约到期后返回 `503/1011`；StatusServer 不可达时也返回 `503/1011`，实测耗时约 1.11 秒。测试后临时 GateServer、ChatServer、StatusServer 均已退出，临时账号已删除，GateServer 构建目录中的 `config.ini` 已恢复原内容；测试脚本和日志留在 `.work/stage07-unit15`。

## 7. 当前架构的完整结果

ChatServer 使用公共 `StatusClient.renew(node)` 在独立节点 worker 中续租；GateServer 使用同一客户端的 `get_available()` 决定登录地址；StatusServer 通过 Redis 租约计算有效节点。节点目录是新登录路由的唯一来源，Token 仍由 GateServer 签发，Qt 仍连接登录响应地址。

本单元改变了 GateServer 的静态配置依赖和登录数据流，删除静态节点列表及 fallback；没有修改 ChatServer Session、在线位置索引、Pub/Sub 广播、MySQL 结构和 Qt 登录界面。GateServer 的目录 RPC 是同步调用，因此单线程事件循环可能阻塞最多约 1 秒；TLS 和服务间身份认证也尚未加入。

本单元验收后，后续可单独讨论是否把用户在线位置目录也迁入 StatusServer，以及如何将广播改成按在线实例定向投递；它们不属于本次登录路由。
