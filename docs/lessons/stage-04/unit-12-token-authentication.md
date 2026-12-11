# 单元 12：Token 认证与 Session 身份绑定

日期：2026 年 11 月 6 日。分支：`stage/04-chatserver-protocol`。

本单元建立一条完整路径：客户端发送用户 ID 和 Token，逻辑线程校验凭据，结果回到 Session strand 后绑定身份，后续回显请求才获准执行。为了让认证帧紧接业务帧也正确，新增每个 Session 自己的请求队列，每次只允许一个逻辑任务在途。现有 ILV 格式、尾部接收、发送队列、Server 会话表和线程数量保持原样。

## 当前实现与本单元边界

修改前，`dispatch_message()` 只接收完整帧、返回响应帧；Session 收到多帧后会立即把它们全部提交给逻辑池，没有用户身份。实际运行旧版本，在端口 `53782` 上不认证就收到 `2002` 回显；发送准备新增的 `2011` 则收到 `2099 / 1003`，表示未知消息。

阶段三完成的是验证码、Redis 和 gRPC，尚无登录服务和 Token 签发。现有 `server/proto/user.proto` 只有注册 RPC 契约，用户 ID 使用 `int64`，还没有注册服务实现。因此本单元仅接受下面这组固定开发凭据：

```json
{"user_id":10001,"token":"uuchat-dev-token-10001"}
```

这组公开凭据只是认证链路的演示数据，不证明真实用户身份。当前没有随机 Token、签发、过期、撤销或 Redis Token 存储；正式登录与签发留到阶段五。开发校验集中在 `MessageDispatcher.cpp` 的 `verify_development_token()`，以后接入真实凭据来源时可以替换这一处校验，不必改变 ILV 编解码。

参考设计有两个版本：`参考/llfcchat/开发文档/day17-登录服务验证和客户端数据管理.md` 通过 StatusServer 查询用户 ID 与 Token 的对应关系，当前参考源码中的 ChatServer 登录处理又直接读取 Redis。本单元只借鉴先校验对应关系、再绑定身份的顺序，没有把参考模块当作 UUchat 已存在的实现，也没有复制单例、数据库加载或 Token 日志。Asio 笔记中的分工继续适用：I/O 负责连接和收发，逻辑线程处理独立业务数据。

## 1. 区分连接 ID、用户 ID 和 Token

| 数据 | 当前作用 | 存放位置 |
|---|---|---|
| Session UUID 字符串 `id_` | 标识 TCP 连接，用于登记、注销和日志 | Session，以及 Server 会话表的键 |
| `user_id_` | 标识认证后绑定的用户，使用正的 int64 | Session，仅在自己的 strand 内访问 |
| Token | 客户端提交的凭据，与用户 ID 一起校验 | 当前请求的 JSON；不长期保存到 Session |

连接建立时已有 UUID，但没有用户身份。认证成功不会替换 UUID，也不会把 Server 会话表改成按用户 ID 索引；本单元没有在线用户表，同一个开发用户可以分别认证两条连接。

`Session.h` 新增：

```cpp
std::optional<std::int64_t> user_id_;
std::queue<protocol::Frame> request_queue_;
bool processing_ = false;
```

`user_id_` 默认是空值，表示未认证；成功后保存 `10001`。不再添加认证布尔值，避免重复状态。`request_queue_` 保存已解码、尚未提交的请求；`processing_` 表示该 Session 是否已有一个逻辑任务在途，包括逻辑函数已完成、结果尚未回到 strand 的时间。3 个成员都只在 Session strand 内读写，不需要原子变量或互斥锁。

线程数量没有变化：2 个 I/O worker 运行同一个 `io_context`，1 个逻辑 worker 处理业务，主线程等待退出。strand 保证同一 Session 的回调不并发，不把 Session 固定到某一个 I/O worker。

## 2. 消息契约与判断顺序

`MessageDispatcher.h` 保留回显编号并增加认证编号：

| 方向 | ID | JSON 示例 |
|---|---|---|
| 认证请求 | `2011` | `{"user_id":10001,"token":"uuchat-dev-token-10001"}` |
| 认证成功 | `2012` | `{"error":0,"msg":"ok","user_id":10001}` |
| 回显请求 | `2001` | `{"text":"hello"}` |
| 回显成功 | `2002` | `{"error":0,"msg":"ok","text":"hello"}` |
| 业务错误 | `2099` | `{"error":1005,"msg":"authentication required","request_id":2001}` |

ILV 头仍是大端序的 2 字节消息 ID 和 2 字节消息体长度，消息体为 UTF-8 JSON，长度上限仍为 1024 字节。认证失败使用统一错误帧 `2099`。`request_id` 仍是被拒绝的消息类型，不是逐条递增的请求序号。成功响应不回传 Token。

| 错误码 | 触发条件 | 对状态的影响 |
|---|---|---|
| `1001` | 需要解析的消息体不是合法 JSON | 保持原身份，可继续请求 |
| `1002` | 当前请求字段不符合约定；认证要求正的 int64 用户 ID 和非空 Token，回显仍要求字符串 text | 不改变原身份，可继续请求 |
| `1003` | 已认证后收到不支持的消息 ID | 保持已认证状态 |
| `1004` | 已有回显业务生成的响应超过长度限制 | 保持已认证状态 |
| `1005` | 未认证时发送认证请求以外的帧 | 仍未认证，不执行普通业务 |
| `1006` | 用户 ID 与 Token 这一对凭据不匹配 | 仍未认证，可重试 |
| `1007` | 已认证连接再次发送认证请求 | 保留原身份，不切换用户 |

`2011` 先走认证分支；其他帧先要求已认证，再按 ID 分发。因此未认证连接发送未知 ID，也先收到 `1005`，已认证后才保留原先的 `1003`。已认证连接再次发送 `2011`，先返回 `1007`，不再解释其 JSON。普通业务拒绝不关闭连接，非法 ILV 和网络错误仍走原有停止路径。

## 3. 为什么有 strand 还要请求队列

旧版 `handle_read()` 可以连续解出认证 A 和回显 B，并立即把两者提交给逻辑池。如果提交时复制身份，两个任务都可能拿到空值。即使逻辑池只有一个线程，A 校验完成也只是把结果投回 I/O；逻辑 worker 随后就能处理 B，此时 I/O 不一定已经绑定身份。

strand 只约束在它内部执行的处理函数，不会把投到另一个线程、等待结果返回的整段过程变成原子步骤。请求队列明确建立这个先后关系：

```text
完整请求入队
    ↓
取队首，并复制当前身份
    ↓ post(logic_pool_)
逻辑线程校验或处理业务
    ↓ post(Session strand)
检查是否停止 → 应用身份结果 → 响应入发送队列
    ↓
才取下一条请求，并复制更新后的身份
```

请求队列保证逻辑任务的顺序；发送队列保证 socket 写操作的顺序。`processing_` 限制一个在途逻辑任务，`writing_` 限制一个在途组合写，二者不能替代。不同 Session 各有队列，不需要等待另一个 Session 的状态往返；当前逻辑池总共仍只有一个 worker，业务计算本身仍串行执行。

## 4. 按执行顺序阅读代码变化

### 4.1 handle_read 和 dispatch：解帧后先排队

`Session.cpp` 的 `handle_read()` 仍先 `decoder_.commit(bytes)`，再循环调用 `try_pop()`，把每个完整帧移给 `dispatch()`。这里不解析认证 JSON，也不修改身份。完成本批切帧后照常调用 `read_next()`，网络读取不会同步等待业务线程；后续完整帧可以入队，半帧仍留在解码器。

`dispatch()` 现在执行：

```cpp
request_queue_.push(std::move(request));
if (!processing_) {
    dispatch_next();
}
```

第一帧入队时空闲，立即提交；后面的帧看到 `processing_ == true`，只入队。请求体通过移动转移所有权，不引用接收 vector，不会依赖下一次接收正在使用的内存。

### 4.2 dispatch_next：取一条请求，再复制身份

新函数只在 Session strand 内、没有在途逻辑任务时调用。`assert(!processing_)` 表达内部调用约束；队列为空就返回，否则执行：

```cpp
auto request = std::move(request_queue_.front());
request_queue_.pop();
processing_ = true;
const auto user_id = user_id_;
const auto executor = strand_;
```

队首已由局部 `request` 接管，等待队列不再保存这一帧；`processing_` 在 `post` 前就设为 `true`，后续读回调不会再提交第二个任务。身份在真正取队首时复制，而不是解帧入队时复制，这是认证顺序正确的关键。`executor` 是同一 strand 的副本，共享原来的串行边界。

第一次 `post` 把请求、身份副本、`self`、执行器和 work guard 交给逻辑池。逻辑 lambda 只调用 `business::dispatch_message(request, user_id)`，不读取或修改 Session 成员。`self` 用来保活并转交返回任务。guard 仍使用 `executor.get_inner_executor()` 创建，延续本项目 Boost/MSVC 已验证的兼容写法；响应调度到外层 strand。

### 4.3 MessageDispatcher：返回响应和可选身份变更

业务入口原来返回 `Frame`，现在返回：

```cpp
struct DispatchResult {
    protocol::Frame response;
    std::optional<std::int64_t> authenticated_user_id;
};
```

`response` 是本次应发送的独立消息，`authenticated_user_id` 只有认证成功才有值。回显成功、认证失败和其他错误都返回空身份变更。业务函数只描述结果，连接状态由所属 strand 写入。

`dispatch_message()` 先识别 `2011`：已有身份则返回 `1007`，没有身份则调用 `handle_authenticate()`。对于其他 ID，身份为空就返回 `1005`，有值才进入原有回显或未知消息分支。旧的 `handle_echo()` 无需改写。

`handle_authenticate()` 依次做 3 件事：解析 JSON，在解析边界把异常转换为 `1001`；检查顶层对象、正的 int64 用户 ID 和非空字符串 Token，失败返回 `1002`；提取字段并调用开发校验函数。字段检查采用短路判断，前面的对象、字段和类型条件通过后才读取后面的值。检查 int64 上限是为了避免把超大 JSON 整数直接转换为用户 ID。

开发校验必须同时满足用户 ID 是 `10001`、Token 与指定值相等。拿正确 Token 搭配另一个用户 ID 也返回 `1006`。成功时才构造 `2012`，并把同一个用户 ID 放入 `authenticated_user_id`。函数不保存请求引用，也不输出 Token。

### 4.4 返回 strand：先绑定，再回包，再取下一条

第二次 `post` 把 `self`、整个业务结果和 guard 移到 Session strand。回调先把 `processing_` 恢复为 `false`；若已经停止，就丢弃结果，不发送、不绑定身份、不处理下一条。

连接仍存活时，执行顺序是：

```cpp
if (result.authenticated_user_id) {
    self->user_id_ = result.authenticated_user_id;
    // 日志只记录连接 UUID 和用户 ID。
}
self->send(result.response.id, result.response.body);
self->dispatch_next();
```

认证结果先写入 `user_id_`，认证响应再进入发送队列，最后下一条请求才读取身份并提交。不必等认证响应真正写到客户端才处理下一条：服务端已认证成功，发送队列保证认证响应排在后面的业务响应之前。

旧 guard 在返回回调结束时释放。如果提交下一条业务，新 guard 会先创建，两个任务之间没有失去 I/O 保活的间隙。原有读写内存的所有权规则没有改变。

### 4.5 stop：丢弃等待请求，在途任务自行收尾

`stop()` 在原有关闭 socket、清空发送队列、提交注销的基础上，也清空请求队列。已提交的逻辑任务仍由 `self` 保活，清空队列不能取消它；结果回到 strand 后看到 `stopped_` 就丢弃。因此停止后的认证不会重新绑定身份，等待中的请求也不会继续提交。

这里保持停止连接就丢弃剩余业务的策略，没有新增排空请求、TCP 半关闭处理或业务任务取消机制。请求队列和已有发送队列目前都没有容量控制。

## 5. 三帧例子的状态变化

客户端一次发送认证 A、回显 B、回显 C。TCP 可以把它们拆成任意几次读取；下面按一次读到三帧说明，分多次读取也遵守相同队列规则：

| 时刻 | `user_id_` | `processing_` | 等待请求 |
|---|---|---|---|
| 连接刚建立 | 空 | `false` | 空 |
| A 被取出并提交 | 空 | `true` | 空 |
| B、C 解码入队 | 空 | `true` | B、C |
| A 返回，绑定身份 | `10001` | `false` | B、C |
| A 响应入发送队列，提交 B | `10001` | `true` | C |
| B 返回并回包，提交 C | `10001` | `true` | 空 |
| C 返回并回包 | `10001` | `false` | 空 |

如果 A 的 Token 错误，A 返回 `1006`，身份保持为空；B、C 开始处理时仍看到空身份，各自返回 `1005`。客户端可以在同一连接重试正确认证。成功后重复认证返回 `1007`，保留原身份。

## 6. 本机实际验证

本轮执行并通过：

```powershell
python -B .work/stage04-unit12/verify.py --baseline
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
python -B .work/stage04-unit12/verify.py
```

baseline 命令在修改前执行，后两个命令在修改后执行。沿用已有 `Visual Studio 18 2026` 生成目录，以 MSVC 构建，没有使用 MinGW，也没有重新配置整个项目。

修改后使用临时端口 `49730` 和 2 条 TCP 连接，总共检查 15 个实际响应：

| 场景 | 实际结果 |
|---|---|
| 未认证发送回显 | `2099 / 1005` |
| 错误 Token，随后继续回显 | 先 `1006`，再 `1005`，失败没有绑定身份 |
| 正确 Token 搭配另一个用户 ID | `2099 / 1006` |
| 认证 JSON 不完整 | `2099 / 1001` |
| 缺少 Token、用户 ID 超出 int64 范围 | 各返回 `2099 / 1002` |
| 一次发送正确认证和两条回显 | 依次收到 `2012 / 0`、`2002 / 0`、`2002 / 0`，内容顺序正确 |
| 已认证后再次认证，再继续回显 | `1007`，随后回显成功 |
| 第二条连接先回显，再认证和回显 | `1005`、`2012 / 0`、`2002 / 0`，未继承第一条连接的身份 |
| 关闭客户端后发送 Ctrl+C | 正常退出，退出码 `0`，错误日志为空 |

结果保存在 `.work/stage04-unit12/baseline.json`、`result.json` 和对应日志，临时脚本与结果不提交。验证以实际网络帧为依据，没有用可能交错的日志推断严格析构顺序。本轮未运行压力测试、Qt 联调或真实 Token 签发验证。旧单元中不认证即可回显的脚本需要先加入认证，不能直接作为当前接口的验收脚本。

## 7. 如何运行和阅读

在项目根目录启动服务：

```powershell
.work/build/ChatServerProtocol-msvc/Release/ChatServer.exe 14514
```

使用支持 ILV 封包的 TCP 客户端，先发送 `2011` 和上面的开发凭据，收到 `2012 / 0` 后发送原有 `2001` 回显请求。也可以把认证和回显连续封装后一次发送；不要发送没有 ILV 头的纯 JSON。停止服务使用 Ctrl+C。完整验证可复用本机 `.work/stage04-unit12/verify.py`。

也可以在另一个 PowerShell 窗口运行下面的 Python 标准库示例，不依赖 Qt 或本机临时验证脚本。它一次发送认证和回显，预期先打印 `2012` 的成功结果，再打印 `2002` 的回显结果：

```powershell
@'
import json
import socket
import struct

def frame(message_id, payload):
    """把 JSON 消息封装为现有 ILV 字节帧。"""
    body = json.dumps(payload).encode('utf-8')
    return struct.pack('!HH', message_id, len(body)) + body

def receive_exact(connection, size):
    """按字段长度接收；TCP 不保证一次 recv 就返回完整字段。"""
    result = bytearray()
    while len(result) < size:
        part = connection.recv(size - len(result))
        if not part:
            raise RuntimeError('unexpected EOF')
        result.extend(part)
    return bytes(result)

with socket.create_connection(('127.0.0.1', 14514), timeout=3) as connection:
    authentication = {'user_id': 10001, 'token': 'uuchat-dev-token-10001'}
    connection.sendall(frame(2011, authentication) + frame(2001, {'text': 'hello'}))
    for _ in range(2):
        message_id, size = struct.unpack('!HH', receive_exact(connection, 4))
        print(message_id, json.loads(receive_exact(connection, size)))
'@ | python -B -
```

建议按 `MessageDispatcher.h` → `MessageDispatcher.cpp` → `Session.h` → `Session.cpp` 的顺序阅读，再沿运行流程复述：完整帧先入队，空闲时复制当前身份提交逻辑线程，校验结果回到 Session strand 后才写身份，先排响应再取下一条；发送队列独立保证写操作顺序。

本单元在这里停止，等待用户验收，不自动推进阶段出口或注册登录实现。
