# 阶段 03 教学单元 01：Redis 验证码存储

日期：2026 年 10 月 21 日

分支：`stage/03-redis-grpc`

提交：`688ed04 feat: store verification codes in Redis`

## 本单元学什么

本单元把 GateServer 的验证码记录从 `LogicSystem` 进程内 `unordered_map` 替换为 Redis。重点是 Redis 字符串键、`SET EX`、`GET`、`DEL`、TTL、覆盖写入、过期键和跨进程错误传播；本单元不接入 gRPC、Node.js、SMTP 或 ChatServer。

## 改动前的问题

阶段二的验证码保存在 `LogicSystem::verification_codes_` 中，记录包含验证码和 C++ 进程内的过期时间。GateServer 重启后所有验证码丢失，多个 GateServer 实例之间也不能共享验证码；过期判断只能由当前进程执行。

## 设计和取舍

验证码使用 Redis 字符串键：

```text
uuchat:verify:<email> -> <six-digit-code>
```

生成验证码时发送 `SET key value EX 300`。同一个邮箱再次请求会覆盖旧值并重新设置 TTL，这个行为适合当前阶段的“最新验证码有效”规则；Redis 服务端负责过期，不需要 GateServer 自己维护定时器。

代码新增了一个很小的 `RedisStore`，只提供当前确实需要的 `set`、`get` 和 `erase`。它使用 Boost.Asio 建立 Redis TCP 短连接并发送 RESP2 命令，没有引入连接池或完整缓存框架；短连接和同步 Redis 操作会占用当前单线程 `io_context`，这是本单元为了保持代码可读和依赖简单而接受的限制，后续需要高并发时再改成异步客户端或连接池。

## 修改的文件和函数

- `server/GateServer/include/RedisStore.h`：定义 Redis 错误类型、读取结果和最小存储接口。
- `server/GateServer/src/RedisStore.cpp`：实现 RESP2 命令编码、连接、写入、按行读取和 bulk body 读取。
- `server/GateServer/include/LogicSystem.h`：移除进程内验证码表，增加 `RedisStore` 和校验处理函数声明。
- `server/GateServer/src/LogicSystem.cpp`：`/get_varifycode` 使用 Redis `SET EX`；新增 `POST /verify_varifycode`，成功后调用 `DEL` 实现一次性消费。
- `server/GateServer/include/const.h`：增加 `1004` 存储不可用、`1005` 验证码错误、`1006` 验证码过期。
- `server/GateServer/include/Server.h`、`src/Server.cpp`、`src/main.cpp`：允许通过第二个命令行参数指定 Redis 端口，便于不停止系统服务地验证 Redis 不可用。
- `server/GateServer/CMakeLists.txt`：加入 `RedisStore` 源文件和头文件。

## 请求和对象执行顺序

生成验证码时，`HttpConnection` 先完成 HTTP 请求读取，再调用 `LogicSystem::handle_get_verification_code()`。业务函数校验 JSON 和邮箱，生成六位验证码，调用 `RedisStore::set()` 写入 Redis；只有 Redis 返回成功后，GateServer 才向客户端返回成功响应。

校验验证码时，业务函数调用 `RedisStore::get()`。Redis 返回值存在时比较验证码，比较成功后调用 `erase()` 删除键；键不存在表示已经过期或没有生成过，验证码不匹配表示输入错误，连接或命令失败则返回存储不可用。`RedisStore` 不把底层错误直接发给客户端，只把详细错误写入服务端日志。

## 错误行为

| 情况 | HTTP | `error` | 说明 |
|---|---:|---:|---|
| Redis 正常写入 | 200 | 0 | 返回开发验证码和 300 秒有效期 |
| 验证码不匹配 | 400 | 1005 | 不删除正确验证码 |
| 键不存在或已过期 | 400 | 1006 | 当前接口统一返回过期 |
| Redis 连接或命令失败 | 503 | 1004 | 不伪装成用户输入错误 |
| 校验成功 | 200 | 0 | 返回成功并删除验证码 |

## 构建和验证方法

Redis 运行服务通过 Windows Redis 包安装并启动在 `127.0.0.1:6379`。`redis-cli ping` 实际返回 `PONG`。

GateServer 构建命令：

```powershell
cmake -S server/GateServer -B .work/gate-build -G "MinGW Makefiles" `
  -DCMAKE_CXX_COMPILER=C:/mingw64/bin/g++.exe
cmake --build .work/gate-build --parallel 4
```

构建实际成功，使用 MinGW g++ 15.2.0、CMake 4.3.3、Boost 1.91.0 和 C++20。

Redis 原生命令验证了以下行为：`SET key code-111 EX 5` 后可以 `GET` 出验证码且 `TTL` 为 5；再次写入 `code-222 EX 5` 后旧值被覆盖、TTL 重新设置；等待 6 秒后 `GET` 为空、`TTL` 为 `-2`。

HTTP 验证结果：

- 生成验证码返回 `error: 0`、六位验证码和 `expire_seconds: 300`；Redis 中同一邮箱键的 `TTL` 实测为 300。
- 错误验证码返回 HTTP 400、`error: 1005`。
- 正确验证码返回 HTTP 200、`error: 0`，再次校验同一验证码返回 `error: 1006`。
- 使用 Redis CLI 写入 1 秒 TTL 的测试键，等待 2 秒后通过 HTTP 校验，返回 `error: 1006`。
- 启动 `GateServer.exe 18083 6390` 指向未监听端口，生成验证码返回 HTTP 503、`error: 1004`。
- 默认 `6379` 服务恢复后再次生成验证码成功。

## 已知限制

本单元使用每次操作建立一个同步 Redis 短连接，Redis 访问会暂时阻塞 GateServer 的单线程事件循环；代码没有连接池、异步 Redis 操作、重试、熔断或密码配置。Redis 地址目前由代码默认值和命令行端口控制，正式部署前应改为外部配置，并且不能把 Redis 密码写入源码或 Git。

当前 `/get_varifycode` 仍在开发模式返回 `code`，方便 Qt 联调；正式邮件服务接入后必须移除验证码回包。`/verify_varifycode` 是本阶段为验证 Redis 读取和一次性消费增加的最小接口，注册提交接口仍未实现。

## gRPC、Protocol Buffers 和 Node.js 状态

本机已有 Node.js 24.19.0、npm 11.17.0 和 `protoc 33.4`，但没有 gRPC C++ 头文件和 `grpc_cpp_plugin`。vcpkg 中存在 `grpc` 和 `redis-plus-plus` port，但安装 MinGW triplet 时因 GitHub 代理下载 Abseil 源码失败；因此本单元没有把“找到 port”误报成“gRPC 已接入”。

参考资料中的 gRPC 链路是：`.proto` 定义 service 和 message，Node.js 使用 `@grpc/grpc-js` 与 `@grpc/proto-loader` 动态加载，C++ 使用 `protoc` 和 `grpc_cpp_plugin` 生成 `*.pb.cc/h`、`*.grpc.pb.cc/h`，CMake 再链接 `gRPC::grpc++`。这条链路会引入跨进程超时、状态码、服务不可用和错误映射，本阶段先完成 Redis 存储闭环，等工具链可用且确认有实际岗位收益后再建立 VarifyServer。

## 面试表达

可以这样说明本单元：

> 我把验证码从 GateServer 进程内存迁移到 Redis，使用邮箱命名空间键保存验证码，并通过 `SET EX` 让 Redis 管理 TTL。同邮箱重复请求会覆盖旧验证码并重新计时；校验时通过 `GET` 区分不存在、错误值和 Redis 故障，成功后用 `DEL` 实现一次性消费。跨进程故障映射为 HTTP 503，用户输入错误和验证码过期仍保持 400，避免把基础设施故障误报成业务错误。

## 本单元结束条件

Redis 存储代码已构建，正常生成、TTL、覆盖、错误验证码、过期验证码、一次性消费和 Redis 不可用场景已实际验证。下一单元应先由用户阅读本文件并复述 `SET EX`、`GET`、`DEL` 和 3 类错误结果，再决定是否继续处理 gRPC/Node.js 评估；在用户确认前不进入下一单元。
