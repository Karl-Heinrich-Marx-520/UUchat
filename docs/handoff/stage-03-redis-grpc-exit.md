# 阶段 03：验证码、Redis 与 gRPC 出口记录

日期：2026 年 10 月 24 日

分支：`stage/03-redis-grpc`

状态：`completed`

## 阶段结论

验证码存储已迁入 Redis，验证码生成和校验已由独立 `VarifyGrpcServer` 负责，GateServer 通过 gRPC 调用。阶段主链路、验证码 TTL、错误验证码、一次性消费、过期行为、VarifyGrpcServer 重启后的验证码恢复，以及 Redis 服务停止、故障映射和服务重启后的数据恢复均已验证。

迁移后的 Redis 命令错误和连接拒绝均已实测。Redis 停止时，申请验证码和校验验证码都返回 HTTP 503、业务码 `1004`；重新启动后，停服前写入并执行 `SAVE` 的验证码仍可成功校验。测试结束后已删除唯一测试键并再次保存，Redis 恢复为 `Running/Automatic`，`DBSIZE=0`。

## 教程中的设计与当前实现

- 教程中的设计：Redis 使用带 TTL 的验证码键；验证码正确后立即删除，形成一次性消费；gRPC `Status` 表示传输层结果，protobuf 响应中的 `accepted/error_code/message` 表示业务结果。
- 当前实现：`VarifyGrpcServer` 在 Redis 中生成、保存和校验验证码；GateServer 负责 HTTP/JSON 输入、路由、调用 gRPC 和映射 HTTP 响应。两个工程使用 MSVC、C++20 和共享的 `server/proto/varify.proto`。
- 当前注册契约：`server/proto/user.proto` 已定义并由 GateServer 生成、编译；没有注册 RPC 服务端、HTTP 注册路由、用户表或密码哈希流程。注册实现不属于本阶段已完成内容。
- Node.js、SMTP 邮件发送没有接入；开发模式仍会回传验证码，便于联调。删除 `server/VarifyGrpcTeaching/` 后，仓库不再保留独立 gRPC 教学客户端工程。

## 本机环境与构建

本轮使用 MSVC `19.50.35730.0`、CMake Visual Studio 生成器和本机 gRPC/Protocol Buffers MSVC Release 库；Redis 服务版本为 `3.0.504`，监听 `127.0.0.1:6379`。本轮实际停止并重新启动 Windows `Redis` 服务；最终服务状态为 `Running`、启动类型为 `Automatic`，`PING` 返回 `PONG`，`DBSIZE` 为 `0`，未修改服务配置。

2026 年 10 月 24 日执行并通过：

```powershell
cmake --build .work/build/GateServer --config Release
cmake --build .work/build/VarifyGrpcServer --config Release
```

构建产物位于 `.work/build/`，生成的 protobuf 文件位于 `.work/generated/`。构建有来自 gRPC 第三方头文件 `IdentityKeyCertPair` 的弃用警告，不影响构建结果。

## 本轮实际验收

GateServer 使用 HTTP 端口 `18089`，VarifyGrpcServer 使用 GateServer 当前配置的 `127.0.0.1:50051`。本轮临时进程和 Redis 服务均在测试结束后恢复到停止前的运行状态；Redis 启动类型仍为 `Automatic`。

| 场景 | 本轮结果 |
|---|---|
| `GET /health` | HTTP 200，业务码 `0` |
| `/get_varifycode` 非法 JSON | HTTP 400，业务码 `1001` |
| `/get_varifycode` 非法邮箱 | HTTP 400，业务码 `1002` |
| 未知路径 | HTTP 404，业务码 `1003` |
| 未知 HTTP 方法 | HTTP 405 |
| 验证码申请 | HTTP 200，返回 6 位验证码 |
| Redis TTL | `redis-cli TTL` 读到 `300` 秒 |
| 错误验证码 | HTTP 400，业务码 `1005` |
| 正确验证码 | HTTP 200，业务码 `0` |
| 同一验证码重复提交 | HTTP 400，业务码 `1006` |
| Redis 键过期 | 将本轮唯一测试键的 TTL 设为 1 秒并等待过期，随后 HTTP 400、业务码 `1006` |
| VarifyGrpcServer 重启 | 重启 gRPC 服务和 GateServer 后，重启前写入 Redis 的验证码仍校验成功，HTTP 200、业务码 `0` |
| Redis 服务停止时申请验证码 | HTTP 503，业务码 `1004` |
| Redis 服务停止时校验验证码 | HTTP 503，业务码 `1004` |
| Redis 服务重启后校验停服前保存的验证码 | HTTP 200，业务码 `0`；停服前已执行 `SAVE` |
| 验收结束后的状态 | Redis `Running/Automatic`，`PING=PONG`，`DBSIZE=0`；GateServer 和 VarifyGrpcServer 测试进程已退出 |

第一次端到端尝试把 gRPC 服务启动在 `55052`，而 GateServer 配置固定使用 `50051`，所以该次请求收到 HTTP 503。核对日志后发现是测试端口不匹配；改用 `50051` 重跑，主链路通过。这不是服务代码缺陷。

## 验证边界

- 本轮实际 Redis 服务停止测试覆盖了 GateServer 到 VarifyGrpcServer 的请求路径，并观察到 Redis 连接拒绝映射为 HTTP 503、业务码 `1004`；`WRONGTYPE` 命令错误也已单独验证。
- HTTP/gRPC 同步调用目前没有配置显式 RPC deadline，因此长时间网络故障下的等待上限仍未验收；这是当前实现的简化点，不影响本轮已验证的 Redis 停服和恢复结果。

## 故障映射修正

本轮用 Redis `RPUSH` 把唯一测试 key 设为 List，再通过 `/verify_varifycode` 触发字符串 `GET` 的 `WRONGTYPE` 命令错误。VarifyGrpcServer 正确捕获 Redis++ 异常并返回业务码 `1004`，但 GateServer 原先把所有 `accepted=false` 都转成 HTTP 400，与存储不可用应返回 HTTP 503 的既有接口约定不符。

`server/GateServer/src/LogicSystem.cpp` 的申请和校验 handler 现在都在一般业务拒绝分支之前单独判断 `ErrorCode::storage_unavailable`，并映射为 HTTP 503。修改后重新构建 GateServer 成功；相同 `WRONGTYPE` 验收返回 HTTP 503、JSON `error: 1004`。测试 key 已删除，Redis `DBSIZE` 回到 0。

Redis 停服测试在管理员权限下完成。验收顺序为：启动两个服务、申请验证码、执行 `redis-cli SAVE`、停止 Windows Redis 服务、验证申请和校验均返回 HTTP 503/业务码 `1004`、启动 Redis、用停服前验证码成功校验，最后删除唯一测试键并再次执行 `SAVE`。临时验收脚本、JSON 结果和服务日志均保存在 `.work/`，不属于项目交付文件。

## 提交与下一步

本次阶段验收只更新并提交本出口记录；工作区中用户修改的 `AGENTS.md` 保持未提交。阶段代码提交历史还包括独立的验证码服务迁移、注册契约和教学工程清理。

阶段三验收已完成。教程设计、当前实现和本机实测结果均已记录；gRPC deadline、Node.js、SMTP、注册/登录/MVP 和用户数据存储留给后续阶段或后续决策，不作为本阶段未完成项。下一步可以进入阶段四 ChatServer TCP 和消息协议。
