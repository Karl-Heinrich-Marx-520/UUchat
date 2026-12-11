# 阶段 4 单元 6：消息 ID 分发与 JSON 回显

日期：2026 年 10 月 25 日。分支：`stage/04-chatserver-protocol`。

单元 5 已由用户验收。本单元把任意合法帧的原样回显改为按消息 ID 选择业务处理，目标是看清“帧合法”和“业务可接受”的区别。只增加一个 JSON 回显业务、明确的错误响应和同步分发入口，不实现 Token、注册、登录、Qt TCP 客户端或线程改造。

## 开始前检查与设计选择

开始时 HEAD 为 `77e3a27`，工作区干净。读取了根目录 `AGENTS.md`、阶段三出口、单元 5 记录、当前 Session、编解码器和 CMake，以及 GateServer 的 JSON 配置和业务代码；对照了根目录 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md` 的 LogicSystem 分发与 JSON 回显设计。

修改前行为来自源码检查：`handle_read()` 原先在每次 `try_pop()` 成功后直接 `send(frame->id, frame->body)`，不判断业务 ID，也不解析 JSON。本轮没有为修改前版本另行启动服务器，因此不把源码检查写成修改前实测。阶段三完成的是验证码、Redis 和 gRPC，不代表当前已有登录或 Token 签发。

参考笔记把回调表、业务线程和发送入口放在一个 LogicSystem 中。本轮只提取“ID 决定处理入口”的思路，使用普通函数 `dispatch_message()` 返回一个 Frame。当前只有一种请求，`switch` 比单例、回调注册表、`std::function` 和线程队列更容易顺着读；以后新增业务时再判断是否需要处理表。

## 当前 TCP 业务契约

ILV 帧仍是 2 字节 ID、2 字节 body 长度，均为大端序，body 必须为 1 到 1024 字节。帧格式没有改，只有 body 的业务含义发生变化。头部长度按 UTF-8 编码后的 JSON 字节数计算，不能按中文字符数计算。

| 方向 | ID | body 示例 | 含义 |
| --- | --- | --- | --- |
| 请求 | `2001` | `{"text":"hello"}` | JSON 回显请求 |
| 成功响应 | `2002` | `{"error":0,"msg":"ok","text":"hello"}` | 返回相同 text 值，不承诺原始 JSON 字节或字段顺序相同 |
| 错误响应 | `2099` | `{"error":1003,"msg":"unknown message id","request_id":65535}` | 业务拒绝；连接保持可用 |

请求必须是 JSON 对象，包含字符串类型的 `text`；空字符串允许，额外字段忽略。成功响应只有 `error`、`msg` 和 `text`。字符串可包含中文、引号、反斜杠和通过 JSON 转义表示的换行或 NUL；不能把未转义的控制字符直接放入 JSON 字符串。

`request_id` 表示本次请求的消息类型，不是每条请求唯一的序号；当前同步处理、按请求到达顺序回包，没有请求序列号或并行业务结果重排。客户端发来 `2002` 或 `2099` 也属于不支持的请求。TCP 编号单独维护，不沿用 Qt 中 HTTP 验证码的 `1001`、注册的 `1002`。

| ChatServer 业务码 | 条件 | 处理 |
| --- | --- | --- |
| `1001` | 已支持的请求 ID，但 JSON 语法或 UTF-8 不合法 | 返回 `2099`，继续接收 |
| `1002` | JSON 顶层不是对象、缺少 text 或 text 不是字符串 | 返回 `2099`，继续接收 |
| `1003` | 不支持的非 0 消息 ID | 返回 `2099`，不解析其 body |
| `1004` | 成功响应序列化后超过 1024 字节 | 改发较小的 `2099`，继续接收 |

这些业务码属于 `uuchat::chat::business::ErrorCode`，不能套用 GateServer 的同数值错误含义。例如这里 `1004` 表示响应过长，不表示验证码存储故障。非法 ILV ID `0`、长度 `0` 或超长帧仍由解码器抛出 ProtocolError 并关闭当前连接，不改成业务错误包；协议错误是无法接受的帧，业务错误是帧有效但业务拒绝。

## 对象关系与改动位置

新增 `server/ChatServer/include/MessageDispatcher.h`，集中定义业务 ID、错误码及分发函数声明；新增 `src/MessageDispatcher.cpp`，实现分发、JSON 回显和错误响应。函数不保存状态，不持有 Session，不碰 socket，不依赖 Server。

```text
Session（仍由 Server 集合与读写回调保活）
  decoder_ -> 完整请求 Frame
                  | 同步借用 const Frame&
                  v
           dispatch_message()
                  | 返回拥有 string 的响应 Frame
                  v
             Session::send()
                  | 编码为独立 vector<char>
                  v
             待发队列 -> 在途写回调
```

Session 新增头文件引用，并把读回调中的直接回显替换为两条语句；头文件的 send 注释、队列日志和 main 的启动提示也改成当前业务含义。Server、协议源码、协议测试以及 Qt、GateServer 和验证码服务都未修改。

CMake 增加两个分发文件和 `UUCHAT_JSON_INCLUDE_DIR`，默认复用 GateServer 的 `D:/cppsoft/vcpkg/installed/x64-windows/include`，配置时检查 `nlohmann/json.hpp` 是否存在，只向 ChatServer 添加私有 include 路径。没有新增下载、HTTP/gRPC 链接或独立 JSON 动态库；MSVC 限制与原有 Visual Studio x64 配置保持不变。

## 按执行顺序阅读代码

### 1. 先恢复完整帧，再进入业务层

`Session::handle_read()` 仍先 `decoder_.commit(bytes)`，结束接收区的准备状态，再用 `while (auto frame = decoder_.try_pop())` 逐帧处理。半帧返回空 optional，保留在解码器中，业务层不会看到一部分 JSON。完整帧到齐后，新增：

```cpp
const auto response = business::dispatch_message(*frame);
send(response.id, response.body);
```

`*frame` 是完整请求对象，body 已拥有自己的 string；分发只在本次函数调用期间通过 const 引用读取它。`response` 是新的局部 Frame，拥有响应消息体。函数返回前业务处理已经完成，没有异步捕获或跨线程引用。

### 2. dispatch_message 先识别 ID

`MessageDispatcher.cpp` 的 `switch (request.id)` 只有一个已支持分支：`kEchoRequest` 调用 `handle_echo(request)`；其他 ID 调用 `error_response()` 返回未知消息错误。因此 ID `65535` 即使 body 为 `not-json`，也先得到 `1003`，不会误报 JSON 解析错误。

`MessageProtocol` 继续只校验 ID 非 0、长度合法和帧是否完整，不承担这张业务 ID 表。未来增加鉴权请求也应在业务入口决定，而不是把编解码器改造成登录处理器。

### 3. handle_echo 在输入边界解析 JSON

先声明 `nlohmann::json input`，再在 try 内执行 `nlohmann::json::parse(request.body)`。这一步按整个 string 的范围解析，不依赖 C 风格字符串长度。非法 JSON 或非法 UTF-8 产生的 JSON 异常只在这里转换为 `1001` 响应；catch 不包围 Session 收发和其他无关代码。

解析成功不代表字段可用，下面的条件从左到右短路求值：

```cpp
if (!input.is_object() || !input.contains("text") || !input["text"].is_string())
```

不是对象时立即拒绝，不继续按对象访问；对象缺少 text 时拒绝，不创建或读取缺失字段；只有字段存在时才检查字符串类型。这三种输入共用一个业务失败分支，返回 `1002`。通过检查后才能安全使用 `input["text"]` 构造响应，避免用错误类型转换或默认值掩盖输入问题。

### 4. 序列化之后检查响应大小

成功路径构造 `{"error":0,"msg":"ok","text":...}`，调用 `dump()` 得到实际发送的 JSON 字节 string。不拼接 JSON 文本，因此引号、反斜杠与控制字符交给 JSON 序列化器处理，也不回传额外输入字段。

响应增加了 `error` 和 `msg`，输入不超过 1024 字节并不能保证输出不超过。实际序列化后检查 `body.size() > protocol::kMaxBodyLength`：超过就用 `1004` 错误包替代，而不是让后续 `encode_frame()` 抛出 ProtocolError，把有效请求当成非法帧并关闭连接。错误包只有固定短说明和一个 uint16 请求 ID，不把长输入再放进响应。

合法时 `return {kEchoResponse, std::move(body)}` 将消息体所有权移入返回 Frame。这里 move 表达所有权转移，不声称整个收发过程零拷贝。空 text 也生成非空 JSON body，满足 ILV 长度不能为 0 的规则。

### 5. error_response 统一构造业务拒绝

内部函数以 `kErrorResponse` 作为响应 ID，把枚举转成数字 `error`，附加固定 `msg` 和原请求 ID，序列化后返回 Frame。JSON 错误与未知 ID 都走相同格式，客户端不必猜错误 body 结构。错误说明都是代码中的短常量，不携带解析器异常详情或原始长消息。

### 6. Session 继续复用既有发送链

`send(response.id, response.body)` 中的 string_view 只借用局部 response 的消息体；`encode_frame()` 在 send 返回前将它复制进独立 vector，并由发送队列接管。因此循环结束、response 销毁、下一帧开始处理，都不会破坏已入队的发送内存。

本单元没有改变 `writing_`、队头转交 unique_ptr、async_write 完成后续发的机制。业务错误只是生成另一种响应，不调用 stop，所以同批错误帧后面的合法请求仍会进入下一轮循环，响应按处理顺序排队。协议错误仍走原有 catch，停止并注销当前连接。

## 线程与停止边界

分发函数仍在读回调所在的唯一 I/O 线程同步执行。本单元只有短 JSON 回显，没有数据库或 RPC，先把处理入口讲清楚；没有新建线程、strand、互斥锁、队列框架或全局单例，也不把简单 JSON 解析描述成必须脱离 I/O 线程的操作。

下一单元若引入独立逻辑线程，才需要把完整消息按所有权交给工作线程，再把响应投递回 I/O executor；本轮不保存悬空引用或开放跨线程 send 入口。当前 stop 依然丢弃待发响应，不等待队列排空，客户端须先收完所需响应再关闭；没有实现半关闭下的排空、背压或业务超时。

## 实际验证记录

2026 年 10 月 25 日，复用 `Visual Studio 18 2026`、x64 和 MSVC 构建缓存，执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
python -B .work/stage04-unit06/smoke.py
```

构建成功，新增源文件实际参与编译。TCP 脚本独立用 `!HH` 封装大端序头，先循环收齐 4 字节响应头，再按长度收齐 body 并解析 JSON，不把一次 recv 当成完整回复。脚本无失败重跑；实际观察如下：

| 场景 | 本轮结果 |
| --- | --- |
| JSON 请求头和 body 分片 | 半头及半体时无响应，完整后返回 `2002` 与 hello |
| 一批 5 条合法请求 | 英文、中文、引号/反斜杠/换行、空字符串及 NUL 值均按序正确回显 |
| 未知 ID `65535` 携带非法 JSON | 返回 `2099` / `1003`，证明先分发后解析 |
| 把响应 ID `2002` 当作请求 | 返回 `2099` / `1003` |
| 非法 JSON、非法 UTF-8 | 各返回 `2099` / `1001` |
| 非对象、缺少 text、text 类型错误 | 各返回 `2099` / `1002` |
| 上述 7 类错误各紧接合法请求 | 同一连接继续成功回显，错误和成功响应顺序正确 |
| 成功响应恰为 1024 字节 | 准确接收；1025 字节成功响应改发 `1004`，随后仍可继续请求 |
| 请求带额外字段 | 成功响应只返回约定字段 |
| 第二条连接发送非法 ILV ID `0` | 只关闭该连接，原连接仍能成功请求 |
| Ctrl+C | 退出码 `0`，2 条连接均注销、析构，监听端口释放 |

客户端完整读取并校验 `24` 个响应，日志中的写启动和写完成数同为 `24`；Session 创建、注销与析构各 `2` 次；仅记录预期的 `1` 次 ProtocolError，没有 Fatal、读错误或写错误。

脚本、日志和 `result.json` 保存在 `.work/stage04-unit06/`，不加入提交。只构建 ChatServer 并运行本单元 TCP 验证，没有运行协议 CTest、Qt、GateServer、Redis/gRPC、大规模压力或性能测试。既有单元 5 的任意二进制原样回显示例属于历史版本，当前必须按本文件的业务 ID 与 JSON body 请求。

## 手工使用与复述

在项目根目录启动 `.work/build/ChatServerProtocol-msvc/Release/ChatServer.exe 14514`，使用能发送 ILV 的 TCP 工具提交 `2001` 与 UTF-8 JSON `{"text":"hello"}`。完整请求字节为：

```text
07 D1 00 10 7B 22 74 65 78 74 22 3A 22 68 65 6C 6C 6F 22 7D
```

头部 `07 D1` 是请求 ID `2001`，`00 10` 是 body 的 `16` 字节。收到 `2002` 即十六进制 `07 D2` 后，按响应头长度收完整 JSON；不要仍要求与请求头或原始 JSON 字节完全一致。更换 body 时必须重算字节长度。再发送 `65535` 与 body `{}`，应收到 `2099` / `1003`；随后在同一连接继续发送合法请求。上述字段和场景已由 Python 脚本验证，十六进制手工工具步骤本身未另行运行。

请能沿代码复述：解码器只交出完整合法帧；分发先看 ID；已支持业务才解析 JSON、检查字段并构造响应；响应检查序列化长度后返回 Session；send 复制入队，既有写链保证顺序；业务错误继续连接，非法 ILV 结束连接。本单元提交后等待用户验收，不自动进入逻辑线程或 Token 校验。
