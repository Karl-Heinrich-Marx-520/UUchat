# 阶段五单元 2：从登录结果到 TCP 连接身份

实现与验证日期：2026 年 11 月 6 日。讲解修订日期：2026 年 11 月 7 日。状态：本机验证完成，待用户验收。

本次提交 `bc205a3` 的目标是把单元 1 的真实注册账号接入阶段四的 TCP 认证，让“用户已经登录”最终变成“这条 Session 已经绑定该用户”。阅读时先理解职责和调用顺序，再沿源码观察数据变化；接口参数、随机数编码、构建和运行记录放在附录查阅。

## 1. 本次设计要补上哪个缺口

单元 1 完成后，GateServer 已保存账号、用户 ID 和密码派生值，ChatServer 却仍只接受写死的 `10001 / uuchat-dev-token-10001`。两边各自能运行，但注册账号与 TCP 连接之间没有真实的身份关联。Bob 注册得到 `10002`，并不能凭注册成功就让 ChatServer 知道某条连接属于 Bob。

因此，本次需要完成两个相接的判断：先由 GateServer 判断“请求者的账号密码是否正确”，再由 ChatServer 判断“这条连接是否持有该用户的登录凭据”。只有第二个判断成功，Session 才保存用户 ID，允许后续业务执行。**本次新增的主要能力，是从账号验证走到连接身份绑定。**

```text
HTTP 登录：
客户端携带账号密码
  → LogicSystem::handle_login()
  → UserStore::authenticate() 验证密码，返回用户 ID
  → TokenStore::issue() 生成 Token，并把凭据写入 Redis
  → HTTP 响应把 user_id 和 token 交给客户端

TCP 认证：
客户端建立连接，发送携带 user_id 和 token 的 2011 帧
  → Session 把完整帧投到逻辑线程
  → MessageDispatcher 调用 TokenStore::verify() 查询 Redis
  → 认证结果投回 Session strand
  → Session::user_id_ 从空值变成真实用户 ID
  → 后续回显请求通过身份检查
```

这里的 HTTP 和 TCP 是两条独立连接。HTTP 登录成功不会自动修改另一进程里的 Session，客户端必须把登录结果带到 TCP 认证请求中。

## 2. 为什么分成这些对象

密码只在 GateServer 校验，Token 用来把这次登录结果传递给 ChatServer。用户 ID 是账号标识，客户端能填写任何整数，所以不能单凭它认证；随机 Token 对应的 Redis 记录，才让 ChatServer 能判断所提交的 ID 是否匹配已签发的凭据。后续普通消息使用 Session 已绑定的身份，不需要每条消息再携带账号密码。

| 对象 | 它解决的问题 | 它交出的结果 |
|---|---|---|
| GateServer 的 `LogicSystem` | 把 HTTP 输入、密码校验和 Token 签发串起来 | 登录 HTTP 响应 |
| `UserStore` | 找到账号并验证密码 | 可选用户 ID |
| `TokenStore` | 让两个进程使用同一份凭据记录 | GateServer 签发 Token；ChatServer 得到校验结果 |
| `MessageDispatcher` | 按消息类型执行认证或普通业务 | 响应帧及可选身份绑定结果 |
| `Session` | 管理 TCP 连接，并在自己的 strand 内保存身份 | 一条已认证或未认证的连接 |

GateServer 的 `LogicSystem` 按值拥有 `UserStore users_` 和 `TokenStore tokens_`；ChatServer 的 `Server` 拥有另一份 `TokenStore tokens_`，Session 只借用它的引用。两个 TokenStore 是不同进程中的不同对象，通过 Redis 共享记录，不是通过共享 C++ 内存通信。

这也是 TokenStore 放在 `server/common/auth/` 的原因：签发方和校验方复用同一套凭据格式。当前只需要两个服务访问已有 Redis，没有为这一步新增 StatusServer 或 RPC。

## 3. 沿着实际调用顺序读源码

以下代码均摘自当前实现。先从登录入口看它调用谁，再进入被调用函数；输入检查和错误响应不必作为第一遍阅读的主线。

### 3.1 登录入口：把“密码正确”变成“可以签发凭据”

先打开 [LogicSystem.cpp](../../../server/GateServer/src/LogicSystem.cpp)，找到 `handle_login()`。前半段把 HTTP JSON 中的账号密码取出并检查格式，主流程从这句开始：

```cpp
const auto user_id = users_.authenticate(username, password);
if (!user_id) {
    connection.set_json_response(http::status::unauthorized,
        error_payload(ErrorCode::invalid_credentials, "invalid username or password"));
    return;
}
```

`user_id` 是局部的可选值。为空就返回登录失败，后面的签发步骤不会执行；有值说明这次输入的密码匹配账号记录，可以把这个用户 ID 交给凭据存储。

继续向下看 `token = tokens_.issue(*user_id)`：它把“已验证的用户 ID”转换成一个可供 TCP 认证使用的 Token。Redis 写入失败时，当前函数返回服务不可用；写入成功才执行末尾的响应：

```cpp
connection.set_json_response(http::status::ok, nlohmann::json{
    {"error", to_int(ErrorCode::success)}, {"msg", "logged in"},
    {"user_id", *user_id}, {"username", username}, {"token", token},
    {"expires_in", auth::kTokenExpireSeconds}});
```

这时变化的是 Redis 凭据记录和客户端拿到的数据，ChatServer 的 Session 还没有因此获得身份。`register_handlers()` 只是为 `/login` 登记这个处理函数；已有 HttpConnection 仍负责读 HTTP 请求和写 HTTP 响应。

### 3.2 进入 UserStore：确认返回的用户 ID 来自密码校验

接着打开 [UserStore.cpp](../../../server/GateServer/src/UserStore.cpp)，找到 `authenticate()`：

```cpp
const auto* user = find_user(username);
if (!user) {
    return std::nullopt;
}
const auto candidate = derive_password(password, user->password_hash);
```

`find_user()` 找到账号表里的原记录，`user` 借用它，不创建新账号。`derive_password()` 用本次输入的密码和记录里已有的盐、迭代次数计算候选值。函数随后比较候选值与原派生值，匹配才返回 `user->id`，否则返回空值；账号记录在这个过程中不变。

设计上的重点是：**登录重现注册时的密码计算，只有密码相符才交出用户 ID。** 注册时调用的 `hash_password()` 会生成新盐，登录不能直接用它来比较；本次提取出 `derive_password()`，正是为了让注册和登录共用计算方法、分别提供相应的盐。

`UserStore::authenticate()` 只回答账号密码是否匹配，不生成 Token，也不决定 HTTP 状态码。`find_user()` 提供只读账号查询，`authenticate()` 在这份记录的基础上完成密码校验。

### 3.3 进入 TokenStore：让登录结果能被另一个进程识别

打开 [TokenStore.cpp](../../../server/common/auth/TokenStore.cpp)，查看 `issue()`：

```cpp
std::string TokenStore::issue(std::int64_t user_id) {
    assert(!account_epoch_.empty());
    auto token = random_token();
    redis_.set(token_key(token), account_epoch_ + ":" + std::to_string(user_id),
               std::chrono::seconds(kTokenExpireSeconds));
    return token;
}
```

这个函数完成三件相接的事：生成随机字符串，把它与用户身份的对应关系写进 Redis，然后返回字符串。以 Bob 为例，保存的数据可以理解成：

```text
键：uuchat:auth:token:<Bob 的随机 Token>
值：<本次账号批次>:10002
过期：3600 秒
```

因此 ChatServer 不必读取 GateServer 的账号表，也不必知道 Bob 的密码；它只需用收到的 Token 查这条记录，确认记录中的用户 ID 与请求一致。`account_epoch_` 是区分网关重启前后账号表的批次标识，具体原因放在附录 A。

`verify(user_id, token)` 正是签发步骤的另一端：检查当前账号批次和 Token 对应记录是否匹配，返回 `bool`。随机字符串怎样编码、Redis 怎样原子读取，暂时都不改变这里的业务关系。

### 3.4 进入 ChatServer：把“凭据有效”转换成身份绑定结果

客户端拿到 HTTP 响应后，用其中的 `user_id/token` 发送 `2011` 帧。打开 [MessageDispatcher.cpp](../../../server/ChatServer/src/MessageDispatcher.cpp)，从 `dispatch_message()` 的认证分支进入 `handle_authenticate()`，可以看到原来的固定凭据比较已经替换为 `tokens.verify(user_id, token)`。

校验失败时函数返回错误响应，身份结果为空；成功时返回：

```cpp
return {{kAuthenticateResponse, nlohmann::json{
    {"error", 0}, {"msg", "ok"}, {"user_id", user_id},
}.dump()}, user_id};
```

理解这个返回语句要对照 [MessageDispatcher.h](../../../server/ChatServer/include/MessageDispatcher.h) 的结果类型：

```cpp
struct DispatchResult {
    protocol::Frame response;
    std::optional<std::int64_t> authenticated_user_id;
};
```

第一个成员是要发给客户端的响应，第二个成员是交给 Session 应用的身份结果。两者用途不同：JSON 中写入 `user_id` 只是回包内容，**不会自动修改 Session；真正请求绑定身份的是第二个成员。**

这让业务函数只处理独立请求和存储查询，不直接访问 Session 状态。原来的消息分发规则也继续有效：未认证连接不能执行普通业务，认证成功后才能回显，同一连接不能再次认证为另一个用户。

### 3.5 回到 Session：连接身份最终在这里改变

最后打开 [Session.cpp](../../../server/ChatServer/src/Session.cpp) 的 `dispatch_next()`。它先复制当前 `user_id_`，把请求投到逻辑线程执行 `dispatch_message(request, user_id, tokens)`，再把结果投回 Session strand。两次 `post` 和请求队列是阶段四已有结构，本次主要给业务调用增加了 TokenStore 引用，替换了凭据来源。

第二次 `post` 的回调里，关键语句如下，节选省略了日志和回调外壳：

```cpp
self->processing_ = false;
if (self->stopped_) {
    return;
}
if (result.authenticated_user_id) {
    self->user_id_ = result.authenticated_user_id;
}
self->send(result.response.id, result.response.body);
self->dispatch_next();
```

顺着读就是：本次业务已返回；连接若已关闭就丢弃结果；否则先应用认证身份，再把响应排入发送队列，最后提交下一条请求。对于 Bob，`user_id_` 在这里从空值变为 `10002`。后续请求复制到的身份不再为空，业务层才能放行。

**身份应用必须先于下一条请求提交。** 如果认证帧和回显帧连续到达，请求队列会让回显等待这次业务往返结束，直到 `user_id_` 已更新才提交。strand 负责串行访问连接状态，请求队列负责这个先后顺序，发送队列负责避免重叠写，各自仍承担原来的职责。

## 4. 把改动连成一次完整执行

现在用 Bob 的一次操作串起这些函数：Bob 注册得到 `10002`，登录请求进入 `handle_login()`；`UserStore::authenticate()` 验证密码，返回 `10002`；`TokenStore::issue(10002)` 保存随机凭据，HTTP 响应将它交给客户端。客户端在 TCP 连接上发送认证帧，逻辑线程查询这份凭据，返回包含 `10002` 的 DispatchResult；Session strand 应用结果，这条连接才成为 Bob 的已认证连接。

此后，回显请求使用 Session 已保存的身份，不重新调用登录接口。连接的 UUID 仍是 `sessions_` 的键，表示“哪条连接”；`user_id_` 表示“这条连接认证成哪个用户”，两者没有合并。

本次提交各处改动的作用可以据此归纳：`UserStore` 补密码验证，`LogicSystem` 补登录编排，新增的公共 `TokenStore` 补跨进程凭据来源，`MessageDispatcher` 替换固定校验，Server/Session 的参数传递让业务能访问存储。CMake 只负责让两个服务链接这份公共实现，不是新增一层业务服务。

阅读源码时，可以依次在 `handle_login()`、`UserStore::authenticate()`、`TokenStore::issue()`、`handle_authenticate()` 和 Session 应用 `authenticated_user_id` 的位置停下，观察“谁传入了什么、谁返回了什么、哪份状态被修改”。能够复述这条路径，就是本单元首先需要掌握的内容。

## 5. 本次完成到哪里

本单元完成了服务端 HTTP 登录到 TCP 身份绑定，已验证 `10001`、`10002` 都能使用各自凭据认证。Qt 登录和 TCP 接入、用户间消息转发尚未实现；登录响应暂不下发 ChatServer 地址，复现示例使用固定本机端口。

账号仍在 GateServer 内存中，当前只支持单个 GateServer。账号批次会拒绝重启前的 Token 再次认证，但不会自动撤销已经绑定身份的 Session；Token 到期也不会主动断开已认证连接。重置演示账号时应同时重启 ChatServer，关闭旧连接。

GateServer 启动时初始化账号批次，因此现在需要 Redis，即使只调用注册或健康检查接口；VarifyGrpcServer 不参与这条主线。密码计算同步运行在网关 I/O 线程，Redis 认证查询同步运行在 ChatServer 的唯一逻辑线程，当前没有性能或扩容结论。

Server 拥有 TokenStore、Session 借用引用，沿用现有正常退出流程，在业务任务收尾前保持存储存活。没有因为新增存储而改写帧编解码、线程池和退出算法。

---

下面是查阅附录，不作为第一遍源码阅读的顺序。

## 附录 A：账号批次和实现参数

账号批次解决的是内存账号表重建后 ID 复用的问题：旧 Alice 是 `10001`，网关重启后新 Carol 也可能获得 `10001`。如果 Redis 只保存 Token 与 ID，旧 Token 在过期前仍可能通过校验。`LogicSystem` 构造时调用 `begin_account_epoch()` 更新活动批次，签发记录带本批次，校验同时匹配当前批次和 ID，因此旧记录不能匹配新批次。旧键等 TTL 到期清理，不扫描或清空 Redis。

`TokenStore::verify()` 用一个短 Lua 脚本把两个读取和比较放在同一次 Redis 执行中，避免网关更新批次夹在两次独立读取之间：

```lua
local epoch = redis.call('GET', KEYS[1])
local credential = redis.call('GET', KEYS[2])
if epoch and credential == epoch .. ':' .. ARGV[1] then
    return 1
end
return 0
```

其中两个键分别是活动批次键、请求 Token 的键，参数是请求用户 ID。Token 不存在、过期、用户 ID 不符或批次不同都返回失败。校验不消费 Token，多次登录也不会使之前签发的 Token 失效；当前没有单点登录或自动踢人。

当前随机 Token 由 Windows CNG 生成 32 字节，再编码成 64 个十六进制字符；密码记录沿用 16 字节随机盐、600,000 次 PBKDF2-HMAC-SHA256 和 32 字节派生值。源码比较遍历全部派生字节，没有据此声称所有登录路径耗时相同。Redis 地址是 `127.0.0.1:6379`，连接和 socket 超时各配置为 500 毫秒，调用仍是同步的。

## 附录 B：接口与构建补充

新增 `server/common/auth/CMakeLists.txt` 定义静态库 `UuchatAuth`，复用现有 vcpkg 的 `redis++::redis++` 和 Windows bcrypt 系统库。两个服务各自 `add_subdirectory(../common/auth auth)`，通过 `uuchat_link_auth()` 链接并复制 `redis++.dll`、`hiredis.dll` 到可执行文件旁。ChatServer 增加 `NOMINMAX`，避免 Windows 宏与 C++ 标准库标识冲突。没有迁移编译器或新建服务。

HTTP 登录请求：

```json
{"username":"alice","password":"alice-password-123"}
```

成功是 HTTP `200`，示意响应如下，`token` 中的占位说明不能拿来认证：

```json
{"error":0,"msg":"logged in","user_id":10001,"username":"alice","token":"<本次签发的 64 字符随机值>","expires_in":3600}
```

| HTTP 登录情况 | HTTP 状态 / JSON error |
|---|---|
| 非法 JSON | `400 / 1001` |
| 字段类型或账号密码格式不合法 | `400 / 1009` |
| 账号不存在或密码错误 | `401 / 1010` |
| 登录时 Redis 操作失败 | `503 / 1004` |

TCP 仍使用 2 字节消息 ID、2 字节正文长度的大端 ILV 头；正文是 UTF-8 JSON。认证请求为 `2011`，正文使用登录返回的 `user_id/token`；成功为 `2012`，正文是 `error/msg/user_id`。

| TCP 情况 | 响应 ID / JSON error |
|---|---|
| 未认证就请求回显 | `2099 / 1005` |
| Token 无效、过期、批次或用户 ID 不匹配 | `2099 / 1006` |
| 已绑定身份后再次认证 | `2099 / 1007` |
| 认证时 Redis 命令失败 | `2099 / 1008` |
| 认证后请求 `2001` 回显 | `2002 / 0` |

HTTP 和 TCP 的错误码属于各自协议命名空间。例如 HTTP `1008` 是账号重复，TCP `1008` 是认证存储错误，不能只看整数脱离接口解释。

## 附录 C：构建和手工重现

<details>
<summary>展开构建命令、启动顺序和最小联调脚本</summary>

在项目根目录使用现有 MSVC 构建目录：

```powershell
cmake --build .work/build/GateServer --config Release --parallel 4
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
```

如果目录尚未配置，先使用与本机一致的生成器配置，然后执行上面的构建命令：

```powershell
cmake -S server/GateServer -B .work/build/GateServer -G "Visual Studio 18 2026" -A x64
cmake -S server/ChatServer -B .work/build/ChatServerProtocol-msvc -G "Visual Studio 18 2026" -A x64
```

Boost、gRPC 和 vcpkg 路径沿用 CMake 的 `UUCHAT_*` 缓存变量；当前新增共享模块使用 `UUCHAT_VCPKG_ROOT`，默认是 `D:/cppsoft/vcpkg`。服务端不使用 MinGW，Qt Kit 没有变化。

确认 Redis 在 `127.0.0.1:6379` 运行后，在两个终端分别启动服务。注册、登录和 TCP 认证不需要启动 VarifyGrpcServer：

```powershell
# 终端 1
& .\.work\build\GateServer\Release\GateServer.exe 8080

# 终端 2
& .\.work\build\ChatServerProtocol-msvc\Release\ChatServer.exe 14514
```

下面是可复制的最小服务端联调示例，使用 Python 标准库，不依赖本机临时验收脚本。先让两个服务以全新进程启动，避免同名示例账号已经注册；重置演示时两个服务一起重启，原因见第 5 节。将代码保存到 `.work/stage05-unit02/demo.py`，在另一个终端执行 `python -B .work/stage05-unit02/demo.py`。

```python
import http.client
import json
import socket
import struct


def post(path, payload, status=200, error=0):
    """检查 HTTP 状态和业务码，保留错误响应体用于判断。"""
    connection = http.client.HTTPConnection('127.0.0.1', 8080, timeout=5)
    connection.request('POST', path, json.dumps(payload),
                       {'Content-Type': 'application/json'})
    response = connection.getresponse()
    body = json.loads(response.read())
    connection.close()
    assert response.status == status and body['error'] == error, body
    return body


def frame(identifier, body):
    """正文先转 UTF-8，长度字段记录字节数。"""
    data = json.dumps(body, ensure_ascii=False).encode('utf-8')
    return struct.pack('!HH', identifier, len(data)) + data


def read_exact(connection, size):
    """循环补齐指定字节数；一次 recv 不保证得到完整帧。"""
    data = b''
    while len(data) < size:
        part = connection.recv(size - len(data))
        if not part:
            raise RuntimeError('unexpected EOF')
        data += part
    return data


def read_frame(connection):
    """先读 4 字节帧头，再按正文长度读取一帧。"""
    identifier, size = struct.unpack('!HH', read_exact(connection, 4))
    return identifier, json.loads(read_exact(connection, size))


logins = []
for name in ('unit02_alice', 'unit02_bob'):
    credentials = {'username': name, 'password': 'demo-password-123'}
    registered = post('/register', credentials, status=201)
    post('/login', dict(credentials, password='wrong-password'),
         status=401, error=1010)
    login = post('/login', credentials)
    assert login['user_id'] == registered['user_id']
    logins.append(login)

# 先验证 Alice 的 Token 不能与 Bob 的 ID 混用。
with socket.create_connection(('127.0.0.1', 14514), timeout=5) as connection:
    connection.sendall(frame(2011, {'user_id': logins[1]['user_id'],
                                    'token': logins[0]['token']}))
    identifier, body = read_frame(connection)
    assert identifier == 2099 and body['error'] == 1006, body

for login in logins:
    with socket.create_connection(('127.0.0.1', 14514), timeout=5) as connection:
        authentication = {'user_id': login['user_id'], 'token': login['token']}
        # 连续发送认证和回显，检查后一个请求能看到刚绑定的身份。
        connection.sendall(frame(2011, authentication)
                           + frame(2001, {'text': '认证后回显'}))
        auth_id, auth = read_frame(connection)
        echo_id, echo = read_frame(connection)
        assert auth_id == 2012 and auth['error'] == 0, auth
        assert auth['user_id'] == login['user_id'], auth
        assert echo_id == 2002 and echo['text'] == '认证后回显', echo
        print('user_id=', login['user_id'], 'authentication/echo passed')
```

示例从注册和登录响应取得真实用户 ID，不把 `10001` 当作所有账号共同的身份；Token 只留在脚本内存中，不打印完整值。服务按 Ctrl+C 正常退出。


</details>

## 附录 D：原实现的实际验证记录

2026 年 11 月 6 日，附录 C 中的两条 MSVC Release 构建命令都实际执行成功。现有 CMake 缓存使用 `Visual Studio 18 2026`；GateServer 仍有既有 gRPC `IdentityKeyCertPair` 弃用警告，没有构建失败。构建后只补充了注释和文档，没有为不影响执行行为的改动重复构建。

本机自动验收使用 `.work/stage05-unit02/verify.py`，实际运行命令为 `python -B .work/stage05-unit02/verify.py`；HTTP 端口为 `64535`，TCP 端口为 `64536`。结果记录在 `.work/stage05-unit02/result.json`，共核对 26 个响应，其中 HTTP 11 个、TCP 15 个。附录 C 的示例用于独立复现核心路径，不是本次完整验收脚本的逐字副本。

| 实际检查 | 观察结果 |
|---|---|
| 注册 Alice 和 Bob，再登录 | 分别得到 `10001`、`10002`；均成功获取 Token |
| 错密码、账号不存在、密码类型错误 | 前两种均为 `401 / 1010`，类型错误为 `400 / 1009` |
| 凭据内容和 TTL | 两个 Token 均为 64 字符且不同；Redis 值包含正确批次和 ID；TTL 均读到 `3600` |
| 未认证回显、混用 ID/Token、旧开发凭据 | 分别为 `1005`、`1006`、`1006` |
| 同一批字节发送认证和回显 | 按序收到 `2012`、`2002`，身份在后续业务提交前生效 |
| 第二个用户认证和回显 | `10002` 成功，不再受固定 `10001` 限制 |
| 已认证连接再次认证 | `1007`，原绑定不切换 |
| 单个测试 Token 过期 | 将本次额外签发的键设为 1 毫秒 TTL，过期后认证为 `1006` |
| 单个测试 Token 键改为错误类型 | 认证为 `1008`；随后回显仍为 `1005`；恢复该键后认证成功 |
| GateServer 重启、账号重建并复用 ID | 旧账号登录失败；新 Carol 取得 `10001`；旧 Token 被拒绝，新 Token 成功 |
| 重启 GateServer 后使用已认证的 Alice 连接 | 仍能回显，确认当前没有自动撤销已绑定连接 |
| 正常退出 | 首个 GateServer、ChatServer、重启后的 GateServer 退出码均为 `0`，3 份 stderr 日志为空 |

过期检查没有等待 1 小时，也没有改变产品中的 `3600` 秒 TTL。错误类型注入只操作本次测试签发的键，随后恢复；它验证的是 ChatServer 的 Redis 命令错误映射，不是 Redis 停服测试。登录的 Redis 不可用 `503` 分支本次没有直接触发，不能把它写成已验证结果。

测试关闭了自己启动的进程和连接，删除了本次签发的测试 Token 键，并恢复测试前的账号批次键状态。没有停止 Redis 服务、修改其配置或清空数据库。构建日志是 `.work/stage05-unit02/gate-build.log`、`chat-build.log`，改动前 `/login` 结果在同目录 `baseline.json`。这些是本机中间记录，不提交为项目源码。

本单元没有修改帧编解码、线程池或退出算法，没有重跑压力测试和无关协议用例，也没有构建或操作 Qt 登录界面。

2026 年 11 月 7 日的本次修订只调整教学文档，未修改程序，也未重复构建或运行上述验证。
