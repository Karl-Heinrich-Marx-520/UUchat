# 阶段七单元 12：GateServer 轮询分配 ChatServer

2026 年 11 月 24 日。单元 11 已由用户验收。本单元让现有 GateServer 在登录成功时给客户端分配一个已配置的 ChatServer 地址；它建立静态节点选择路径，不实现节点健康检测或动态负载均衡。

## 本单元目标和边界

此前客户端在构造 `ChatConnection` 时就从本地 `config.ini` 读取唯一 ChatServer 地址。即使同时运行两个 ChatServer，用户也只能连向配置中的那个实例，启动第二个服务不会自动进入登录分配流程。

本单元把静态节点表放在 GateServer 配置里。一次成功登录依次完成账号校验、Token 签发、选择节点，并在 HTTP JSON 中一起返回身份凭据和 ChatServer 地址。Qt 用返回地址创建 TCP 连接，连接成功后继续使用原 `2011` Token 帧认证。GateServer 单线程 I/O 拥有轮询索引，不需要锁或新线程。

节点列表只是配置静态地址。服务停机或网络不可达时，当前客户端连接会失败；本单元不检测健康、不按连接数选节点、不自动重试另一实例、不新增 StatusServer/gRPC，也不改变 Token 和 ChatServer 的 Session 认证协议。节点列表缺省时登录响应不含路由字段，客户端使用现有本地地址配置作为兼容路径。

## 配置怎样进入 GateServer

`server/GateServer/config.ini` 定义连续编号的节点：

```ini
[ChatServers]
count = 2

[ChatServer1]
host = 192.168.1.10
port = 14514

[ChatServer2]
host = 192.168.1.11
port = 14514
```

GateServer CMake 的既有 post-build 命令会把这份文件复制到可执行文件旁。`main.cpp` 的 `load_chat_servers(argv[0])` 用 executable 路径定位旁边的 `config.ini`，用 Boost.PropertyTree 读取 `ChatServers.count`，再依次读取 `[ChatServer1]` 至 `[ChatServerN]` 的 host 和 port。端口为 `1–65535` 才转成 `std::uint16_t` 保存；节点配置缺省时返回空列表，使已有单节点部署不需要立刻修改配置。

启动阶段将节点 vector 按值移入 `Server`，再由构造函数移给 `LogicSystem`。读取只发生在启动时；登录请求不重复读磁盘，也不改变节点表。成员 `chat_servers_` 保存有序地址，`next_chat_server_` 保存下一次成功登录要选的下标。当前 GateServer 只有一个 I/O 线程，所以这两个成员由登录处理路径串行访问。

## 选择点放在登录成功路径

改动前，`LogicSystem::handle_login()` 在完成用户校验和 Redis Token 写入后，直接拼装固定登录 JSON。现在先构造原有响应对象，再检查节点表：

```cpp
if (!chat_servers_.empty()) {
    const auto& chat_server = chat_servers_[next_chat_server_];
    response["chat_server"] = {
        {"host", chat_server.host}, {"port", chat_server.port}};
    next_chat_server_ = (next_chat_server_ + 1) % chat_servers_.size();
}
```

只有认证成功并且 Token 已成功保存后，执行才会到达这段代码。账号错误、格式错误或 Redis 写入失败都提前返回，不消耗节点位置。余数运算让下标在列表尾部后回到 0；每个响应都复制所选 endpoint 的 host/port，不暴露 GateServer 内部下标。

随后 `set_json_response()` 发送同一个响应对象。配置有节点时增加 `chat_server: {host, port}`；没有节点时 JSON 内容仍与旧登录契约相同。这使登录响应承担一次短期路由结果，但不更改 Token、有效期或账号字段。

## Qt 按登录响应连接

`LoginDialog::slot_login_mod_finish()` 原先只检查 `user_id` 和 `token`，然后把两者传给 `ChatConnection::start()`。现在它还检查可选的 `chat_server` 对象：host 必须是非空字符串，port 必须是 `1–65535` 的整数。路由对象缺失时保留空 host 和 0 port，表示使用本地默认值；路由对象存在但格式无效时，在建立 TCP 连接前停止本次流程并恢复登录界面。

`ChatConnection` 构造时仍从客户端配置保存 `default_host_` 和 `default_port_`，作为没有网关路由时的兼容地址。`start()` 增加两个可选参数，在清理旧连接、设置用户身份和 Token 后选定本次连接地址：

```cpp
const auto& host = chat_host.isEmpty() ? default_host_ : chat_host;
const auto port = chat_port == 0 ? default_port_ : chat_port;
socket_->connectToHost(host, port);
```

因此地址只对本次登录连接生效，没有覆盖本地默认配置。TCP `connected` 回调不变：它发送 `2011 {user_id, token}`，等 ChatServer 回 `2012` 后，客户端才视为认证完成并启动原有页面同步。

执行链现在是：

```text
Qt -> GateServer：账号密码
GateServer：校验账号 -> 写 Token -> 选择配置节点
GateServer -> Qt：user_id、token、chat_server.host/port
Qt -> 指定 ChatServer：TCP 建连 -> 2011 Token 认证
ChatServer -> Qt：2012 -> 进入已认证聊天流程
```

职责变化仅发生在登录路由边界：GateServer 从单纯签发凭据变成同时选取一个静态 ChatServer 节点，Qt 从固定选点变成优先服从登录响应。LogicRouter、Server/Session 的所有权和 strand、在线租约、消息转发与 ILV 协议都保持不变。

## 验证与限制

MSVC Release GateServer、正式 Qt 和使用当前客户端源码的 Qt 测试程序均构建通过。真实两个 ChatServer 联调确认连续两次成功登录依次获得节点 1 和节点 2，并都能在对应节点完成 Token 认证；一次错误密码登录不推进选择位置。Qt 测试将本地回退端口设置成未启动端口，仍通过 GateServer 返回的节点地址完成登录认证。另以不含 `ChatServers` 的旧配置运行 GateServer，确认响应不附带路由并由 Qt 连接本地回退地址。测试账号、Token、服务进程和可执行文件旁临时配置均已清理或恢复。

轮询只根据本 GateServer 的登录次数分配。多个 GateServer 各自维护自己的下标，重启后从第一个节点重新开始；因此多网关之间不保证全局均匀。它也不考虑节点可达性、资源使用和租约数。后续若要处理健康与容量，再独立设计节点注册/状态来源、选择规则以及连接失败后的重试策略，不由本单元暗中补入。
