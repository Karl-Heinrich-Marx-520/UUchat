# 阶段 04：ChatServer TCP 与消息协议出口记录

日期：2026 年 11 月 6 日。

阶段分支：`stage/04-chatserver-protocol`。状态：`completed`，用户已在本次对话确认验收。

验收范围是阶段四的 TCP、协议、连接生命周期、并发边界和开发凭据认证；真实账号登录、Token 签发和双客户端互聊属于阶段五，未计为已完成功能。

## 当前实现

`server/ChatServer/` 已有独立的 MSVC/C++20 CMake 工程、`ChatServer` 可执行目标、`ChatProtocol` 库和 `ChatProtocolTest`。教学单元 1 至 12 位于 `docs/lessons/stage-04/`，单元 4 另有尾部接收缓冲区补充讲解。

| 模块 | 当前行为 |
|---|---|
| Server | 监听 `127.0.0.1`，默认端口 `14514`；可通过启动参数修改端口 |
| 会话表 | `unordered_map<string, shared_ptr<Session>>`，键是 UUID v4 连接 ID；Server 复用随机生成器 |
| ILV | 大端序 uint16 消息 ID、uint16 消息体长度，头部共 4 字节；消息体为 1 至 1024 字节 |
| FrameDecoder | `prepare()` 提供 vector 尾部、`commit()` 确认实际接收长度、`try_pop()` 提取完整帧；保留半帧并处理多帧 |
| Session | `self` 保活异步任务；每个 Session 的连接状态、解码器和队列由自己的 strand 串行访问 |
| 业务处理 | 独立 `boost::asio::thread_pool(1)` 运行 `dispatch_message()`；结果投回 Session strand |
| 请求队列 | 每条连接最多一个在途逻辑任务；结果应用后才提交下一条，保证认证与业务之间的顺序 |
| 发送队列 | 最多一个在途 `async_write`；帧内存由写完成回调持有 |
| 身份绑定 | `optional<int64_t> user_id_` 为空时未认证；认证成功后在 Session strand 写入用户 ID |
| I/O 线程池 | `AsioThreadPool` 拥有一个 io_context、work guard 和 2 个 I/O worker；另有 1 个逻辑 worker，主线程等待退出 |
| Server 并发边界 | Server strand 串行访问 acceptor、UUID 生成器和会话表 |
| 正常退出 | Ctrl+C 请求 Server 停止；Session 幂等关闭、清空等待队列、提交一次注销；等待 I/O worker 和逻辑 worker 收尾 |

尾部接收省去了旧 Session 固定数组到解码器的中间复制；`try_pop()` 仍会构造拥有独立字符串的 Frame，并移动剩余字节，不是端到端零拷贝。读操作完成前不能扩容、移动或切分它正在使用的 vector。

UUID 只标识连接，不是用户 ID 或 Token。Server 会话表仍按连接登记；当前没有用户到 Session 的在线索引，也没有重复登录限制。

## 协议和认证边界

| 请求 | 响应 | 说明 |
|---|---|---|
| `2011`，`{"user_id":10001,"token":"uuchat-dev-token-10001"}` | `2012`，`{"error":0,"msg":"ok","user_id":10001}` | 唯一固定开发凭据 |
| `2001`，`{"text":"hello"}` | `2002`，`{"error":0,"msg":"ok","text":"hello"}` | 认证后回显，不是用户之间转发 |
| 业务拒绝 | `2099`，包含 `error`、`msg`、`request_id` | `request_id` 是被拒绝的请求类型，不是请求序列号 |

错误码为：`1001` 非法 JSON，`1002` 字段不符合约定，`1003` 已认证后的未知消息 ID，`1004` 回显响应超长，`1005` 未认证，`1006` 凭据不匹配，`1007` 重复认证。未认证的非认证请求统一先返回 `1005`。认证失败可以重试；认证成功后再次认证返回 `1007`，保留原身份。业务拒绝保持连接，非法 ILV 或网络终止走 `Session::stop()`。

一次请求的执行顺序是：解码后进入请求队列，在空闲时取队首并复制当前身份，第一次 post 投到逻辑池，业务返回独立响应和可选身份变更，第二次 post 回到 Session strand，检查 stopped 后应用身份、排响应，再提交下一条。work guard 保活底层执行器，strand 串行化状态访问，shared_ptr 保活对象，发送队列避免重叠写；四者职责不同。

开发校验集中在 `MessageDispatcher.cpp::verify_development_token()`，只比较固定用户 ID 与字符串。当前没有真实账号校验、Token 签发、随机凭据、Token 过期或撤销，不能据此证明真实用户身份。阶段五接入实际签发和校验来源，是否使用 Redis 或 gRPC 按实际需要决定，不预设新增 StatusServer。

## 本轮实际验证

在已有 `Visual Studio 18 2026` 生成目录中，以 MSVC Release 执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer ChatProtocolTest --parallel 4
ctest --test-dir .work/build/ChatServerProtocol-msvc -C Release -R '^ChatProtocolTest$' --output-on-failure
python -B .work/stage04-unit12/verify.py
```

构建成功，`ChatProtocolTest` 为 `1/1` 通过。该测试覆盖固定字节的大端序封包、半头和半体、多帧、保留前缀的尾部接收、零字节 commit，以及非法 ID 和长度。Release 下也保留 assert 检查。

TCP 验证在临时端口 `56954` 建立 2 条连接，核对 15 个实际响应：

| 场景 | 本轮结果 |
|---|---|
| 未认证回显 | `2099 / 1005` |
| 错误 Token 后继续回显 | `1006` 后仍为 `1005` |
| 正确 Token 搭配另一用户 ID | `2099 / 1006` |
| 非法认证 JSON | `2099 / 1001` |
| 缺少 Token、用户 ID 超出 int64 范围 | 各为 `2099 / 1002` |
| 一次发送认证和两条回显 | 依次为 `2012 / 0`、`2002 / 0`、`2002 / 0`，内容顺序正确 |
| 已认证后再次认证，再回显 | `1007`，随后回显成功 |
| 新连接先回显，再认证和回显 | `1005`、`2012 / 0`、`2002 / 0`，没有继承另一连接的身份 |
| 关闭客户端后 Ctrl+C | 退出码 `0`，错误日志为空 |

本轮结果与日志复制保存在 `.work/stage04-exit/auth-result.json`、`server.out.log` 和 `server.err.log`，临时脚本及产物不提交。

另复用单元 11 的历史验证，不把它当作本轮重跑结果：端口 `52878`、4 条连接、8 次回显，EOF 和非法协议按连接注销，Ctrl+C 关闭 2 条活跃连接，观察到 2 个 I/O worker 参与响应，退出码 `0`。详见 `docs/lessons/stage-04/unit-11-io-thread-pool.md`。该脚本早于认证要求，不能不加认证就直接用于当前服务。单元 11 中命名为 `request_exit` 的 lambda 已在后续小提交中内联，当前以 main.cpp 为准。

本轮没有重测 GateServer、Redis 或 gRPC，没有运行压力测试或 Qt 联调，也未验证吞吐、延迟或所有并发路径。

## 构建和运行方式

项目根目录为 `D:/cppsoft/codex/ChatGPT/UUchat`。CMake 默认 Boost 路径是 `D:/cppsoft/boost_1_91_0/boost_1_91_0`，nlohmann/json 头文件路径是 `D:/cppsoft/vcpkg/installed/x64-windows/include`；可通过 `UUCHAT_BOOST_ROOT` 和 `UUCHAT_JSON_INCLUDE_DIR` 调整。服务器必须使用 MSVC，不使用 MinGW。

已有构建目录可直接使用上面的 build 和 ctest 命令。首次建立目录时可按以下示例配置；本轮复用缓存，没有重跑此配置命令：

```powershell
cmake -S server/ChatServer -B .work/build/ChatServerProtocol-msvc -G "Visual Studio 18 2026" -A x64
```

运行：

```powershell
.work/build/ChatServerProtocol-msvc/Release/ChatServer.exe 14514
```

ChatServer 当前不需要启动 GateServer、VarifyGrpcServer 或 Redis。使用支持 ILV 的客户端先认证，再发送回显；可直接运行单元 12 文档第 7 节的 Python 标准库示例，该示例不依赖临时验证脚本。Ctrl+C 停止服务。

## 已知限制与未验证路径

- 正常 Ctrl+C 退出已验证，I/O worker 异常退出和线程启动失败未做故障注入。代码检查可见：worker 异常回调请求 Server 停止，却未取消 signal_set 的异步等待，剩余 I/O worker 可能无法自然结束；这是静态检查发现的等待风险，不是已验证的异常退出闭环。本次只记录，不扩大收尾范围修改线程模型。
- 停止连接时丢弃等待请求和待发响应，在途逻辑任务返回后丢弃结果；没有排空业务、半关闭或强制取消任务机制。请求队列和发送队列没有容量控制。
- Server 和 Session 的部分多线程 cout 日志可能字符交错，不能用它们证明严格的析构次数或执行顺序。网络响应和退出状态是本轮主要验证依据。
- 没有真实 Token 签发、用户在线路由、双用户转发、心跳、超时踢出、聊天存储或 Linux 部署。已建立 strand 边界不等于未来新增共享状态自动安全。

## 路线决策与下一阶段入口

验证码模块自 2026 年 11 月 6 日起冻结扩展，保留阶段三的 Redis/gRPC 代码和验收记录，不再作为注册、登录或聊天演示的必经流程。现有 Qt 表单和注册契约仍有旧字段，文档路线调整不代表代码已经解除依赖。

下一阶段第一个单元只处理最小账号密码注册：先确定账号字段和存储方式，保留账号唯一性与必要的密码安全存储，邮箱可选，并在该单元一起调整验证码依赖。之后再逐单元完成登录签发、真实 Token 校验、Qt TCP 接入和双客户端文本聊天。不要一次实现整个阶段五。

本阶段最终业务代码包含 `419610b`，验证码路线调整为 `2c41b46`；本次出口记录和状态同步另行提交到阶段分支，用户验收后合入 main。保留阶段分支，本轮不创建或更新阶段五分支，不自动开始下一单元。
