# 教学单元 09：把验证码业务整体迁移到 VarifyGrpcServer

日期：2026 年 10 月 23 日

分支：`stage/03-redis-grpc`

## 本单元学什么

单元 08 只把验证码的「生成」搬到 VarifyGrpcServer，GateServer 还要自己写 Redis。本单元完成剩余迁移：`/verify_varifycode` 也改走 gRPC，GateServer 删除 RedisStore、redis++ 和 hiredis 依赖，变成纯 HTTP 网关。业务归属从「两个服务各管一半」收敛成「VarifyGrpcServer 独占验证码业务，GateServer 只负责 HTTP 解析和转发」。

## 改动前的问题

单元 08 结束时，验证码的生命周期被拆在两个进程：VarifyGrpcServer 生成，GateServer 写 Redis 并在校验时读取。这个切分有两个实际问题：

- 验证码的 TTL、key 命名、一次性消费逻辑在 GateServer 里，但生成动作在 VarifyGrpcServer 里。改任何一个参数都要动两个项目。
- GateServer 仍然链接 redis++ 和 hiredis，构建产物里带上了用不到的依赖。如果以后要给 GateServer 换部署方式（比如容器化），Redis 客户端是多余的运行时依赖。

业务归属不清晰是架构问题，不是代码风格问题。本单元把它收敛。

## 设计决定

### VerifyCode 的错误分层

沿用单元 06 和 08 的设计：`grpc::Status` 管传输层，`reply.error_code` 管业务层。`VerifyCodeReply` 里有三个字段：

| 场景 | status | accepted | error_code | message |
|---|---|---|---|---|
| 邮箱或验证码为空 | OK | false | 1002 | email or code is empty |
| Redis GET/DEL 异常 | OK | false | 1004 | storage unavailable |
| 验证码不匹配 | OK | false | 1005 | verification code is incorrect |
| key 不存在（已过期或已消费） | OK | false | 1006 | verification code expired |
| 校验成功 | OK | true | 0 | verification code verified |

1006 是单元 08 之前 GateServer 自己判断「Redis 里没有这个 key」时的错误码，本单元把它搬到 gRPC 服务端，语义不变。GateServer 收到 1006 时转 HTTP 400 + `verification_code_expired`，其他业务错误统一转 HTTP 400。

### GateServer 删除 RedisStore，不留对照代码

一开始想把旧的 Redis 直连版本留作参考（命名为 `handle_verify_verification_code_redis`），但编译时发现旧函数引用的局部变量在新的 handler 结构里不存在了。与其修一份死代码，不如直接删。理由：

- 单元 08 的教学单元文档已经记录了旧实现的样子，Git 历史（提交 `b666109` 之前的版本）也能随时翻到，不需要在代码里保留副本。
- 死代码会随时间腐化，下次有人改 `RedisStore` 接口时要顺带维护一个永远不会被调用的函数。
- 「对照价值」应该体现在文档里，代码里应该只有当前真实使用的路径。

这个决定和单元 03「删除防御性分支」的思路一致：不要用「以防万一」的理由保留用不到的代码。

### 一次性消费的时机

服务端在校验成功后立即 `DEL`，而不是等 TTL 过期自然消失。这保证同一个验证码只能用一次——就算客户端在有效期内重复提交，第二次会拿到 1006。这是验证码业务的标准做法，单元 08 之前 GateServer 的实现也是这个语义，迁移后保持不变。

### proto 新增 message

`VerifyCodeRequest` 和 `VerifyCodeReply` 是新 message，字段编号从 1 开始，不受 `GetCodeReply` 已占用编号的影响。protobuf 的编号唯一性约束作用在**每个 message 内部**，不同 message 之间可以复用编号。

## 代码变化

### `server/proto/varify.proto`

```proto
message VerifyCodeRequest {
  string email = 1;
  string code = 2;
}

message VerifyCodeReply {
  bool accepted = 1;
  int32 error_code = 2;
  string message = 3;
}

service VarifyService {
  rpc GetCode(GetCodeRequest) returns (GetCodeReply);
  rpc VerifyCode(VerifyCodeRequest) returns (VerifyCodeReply);
}
```

### `server/VarifyGrpcTeaching/src/server.cpp`

`VarifyServiceImpl` 新增 `sw::redis::Redis redis_` 成员，构造函数用 `tcp://127.0.0.1:6379` 初始化。这个地址和 GateServer 之前用的 `kRedisHost`/`kRedisPort` 是同一个值，只是搬家到服务端。

`GetCode` 在返回成功前把验证码写入 Redis：

```cpp
const auto code = make_verification_code();
try {
    redis_.set(verification_key(request->email()), code,
               std::chrono::seconds(kVerificationExpireSeconds));
} catch (const sw::redis::Error& error) {
    reply->set_accepted(false);
    reply->set_error_code(1004);
    reply->set_message("storage unavailable");
    return grpc::Status::OK;
}
reply->set_message("verification request accepted");
reply->set_code(code);
return grpc::Status::OK;
```

`VerifyCode` 分三段：读、比、删，每段都有独立的 Redis 异常保护：

```cpp
// 读
const auto value = redis_.get(verification_key(request->email()));
if (!value) {
    reply->set_accepted(false);
    reply->set_error_code(1006);
    reply->set_message("verification code expired");
    return grpc::Status::OK;
}
// 比
if (stored != request->code()) {
    reply->set_accepted(false);
    reply->set_error_code(1005);
    reply->set_message("verification code is incorrect");
    return grpc::Status::OK;
}
// 删
redis_.del(verification_key(request->email()));
reply->set_accepted(true);
reply->set_error_code(0);
reply->set_message("verification code verified");
return grpc::Status::OK;
```

读和删之间没有事务保护，极端情况下两个并发请求可能都读到同一个值然后都通过校验。本单元不处理这个并发问题——GateServer 当前是单线程 HTTP 处理，VarifyGrpcServer 的 gRPC 默认线程池虽然能并发，但教学阶段先保证语义清晰。以后可以改成 Lua 脚本原子化「比较并删除」，那是独立的教学主题。

### `server/GateServer/include/VarifyClient.h` 和 `src/VarifyClient.cpp`

新增 `VarifyVerifyCodeResult` 结构体和 `verify_code` 方法：

```cpp
struct VarifyVerifyCodeResult {
    VarifyClientError error = VarifyClientError::none;
    bool accepted = false;
    int error_code = 0;
    std::string message;
};

VarifyVerifyCodeResult verify_code(std::string_view email, std::string_view code);
```

实现和 `get_code` 同构，只是没有 `code` 字段（校验响应里不需要回传验证码）。两个方法共享同一个 `Impl`，也就是同一个 `grpc::Channel` 和 `Stub`，连接复用的设计在单元 08 已经建立，这里只是多加一个方法。

### `server/GateServer/src/LogicSystem.cpp`

`handle_verify_verification_code` 的 Redis 相关步骤（读、比较、删除）全部替换为一次 `varify_client_.verify_code(email, code)` 调用。返回 1006 时转 `ErrorCode::verification_code_expired`，其他非零 `error_code` 用 `static_cast<ErrorCode>(rpc_result.error_code)` 转 HTTP 400。错误码整数值两边对齐（都是 1001-1006 范围），所以强转是安全的。

`LogicSystem` 构造函数签名从 `(redis_host, redis_port, varify_server_address)` 变成 `explicit LogicSystem(std::string varify_server_address)`。`Server` 和 `main.cpp` 顺着一层一层改，`main.cpp` 不再接受 redis 端口参数。

`make_verification_code()` 和 `verification_key()` 这两个静态方法从 `LogicSystem` 删除——生成和 key 命名都搬到服务端了。对应的 `#include <random>` 也删掉。

### `server/GateServer/include/const.h`

删除 `kRedisHost` 和 `kRedisPort`。`kVerificationExpireSeconds` 保留，因为 GateServer 还要在 HTTP 响应里返回 `expire_seconds` 字段。注释更新为「实际过期由 VarifyGrpcServer 的 Redis TTL 控制」，明确这个值只是告诉客户端，真正的过期动作在服务端。

### `server/GateServer/CMakeLists.txt`

删除 redis++ 和 hiredis 的 `find_package`、`target_link_libraries` 条目，以及 `RedisStore.h`/`RedisStore.cpp` 两个源文件。GateServer 的链接依赖只剩 gRPC 生成的代码和系统库，构建产物更小，部署时也不再需要 hiredis 的 DLL。

## 运行验证

三个服务都启动后，走完整链路：

```text
1. POST /get_varifycode {"email":"integration@example.com"}
   -> 200 {"code":"467324","email":"integration@example.com","error":0,...}

2. POST /verify_varifycode {"email":"integration@example.com","code":"467324"}
   -> 200 {"email":"integration@example.com","error":0,"msg":"verification code verified"}

3. 再次用同一个 code 请求 /verify_varifycode
   -> 400 {"error":1006,"msg":"verification code expired"}
```

第 3 步确认一次性消费生效：验证码在校验成功后立即从 Redis 删除，重复提交拿到 1006 而不是 1005（不是「验证码错误」而是「验证码已过期/已消费」），语义和迁移前一致。

## 架构对比

```text
迁移前（单元 08 结束时）：

HTTP 客户端
  -> GateServer
       -> VarifyGrpcServer（生成验证码）
       -> Redis（写入 + 读取 + 删除）

迁移后（本单元）：

HTTP 客户端
  -> GateServer（纯 HTTP 解析和转发）
       -> VarifyGrpcServer（生成 + 写 Redis + 校验 + 删除）
```

迁移后 GateServer 的职责只剩 HTTP 协议处理和业务参数校验（邮箱格式、验证码格式），所有涉及数据存储的决策都集中在 VarifyGrpcServer。这是微服务架构里「网关不做业务决策」的常见模式，本单元用最小的代码量完成了这个转变。

## 常见问题

**Q：为什么 GateServer 不再把 Redis 写入放在 GetCode 的 gRPC 响应之后？**
A：因为写入动作本身搬到服务端了。客户端拿到响应时，Redis 里已经有验证码，不需要 GateServer 再做一次「先 RPC 后写库」的两步操作。如果服务端写 Redis 失败，`GetCode` 会返回 `error_code=1004` 而不回传验证码，客户端不会拿到一个「看起来成功但实际不可用」的响应。

**Q：VerifyCode 里读和删不是原子的，并发下会怎样？**
A：两个并发请求可能都读到同一个值然后都通过校验，验证码被消费两次。本单元不处理这个并发问题，因为 GateServer 是单线程 HTTP 处理，VarifyGrpcServer 虽然默认开多线程 gRPC 线程池，但教学阶段先保证语义清晰。以后可以改成 Lua 脚本原子化，或者用 Redis 的 `WATCH`/`MULTI` 事务。这是后续独立的教学主题。

**Q：为什么错误码 1004 在 `GetCode` 和 `VerifyCode` 里都表示「存储不可用」？**
A：业务语义相同——都是「Redis 访问失败，无法完成本次操作」。GateServer 收到 1004 统一转 HTTP 503 + `storage_unavailable`，客户端不需要区分是哪一步失败。如果以后要精细化（比如区分「写失败」和「读失败」），可以拆成两个错误码，本单元保持最简。

**Q：`GetCodeReply.code` 在校验失败时不返回，客户端怎么知道是哪一步失败？**
A：`VerifyCodeReply` 本身就不含 `code` 字段。校验是客户端主动提交验证码，服务端只需要回答「对不对」和「为什么不对」，不需要回传验证码。`message` 字段承担「为什么不对」的信息，`error_code` 让客户端做程序化判断。这是响应设计的基本原则：只返回调用方需要的字段。

**Q：GateServer 删掉 RedisStore 后，单元 04 的教学内容还有意义吗？**
A：有。单元 04 教的是「怎么把第三方客户端封装成业务友好的接口」，这个封装手法（错误分层、接口收敛、Pimpl 隔离）在本单元的 `VarifyClient` 里完全复用。`RedisStore` 这个类虽然删了，但它代表的**分层思想**是后续所有存储层封装的基础。教学文档的价值在于手法，不在于某个具体类的生死。

## 下一步

GateServer 现在只依赖 HTTP 协议栈（Boost.Beast）和 gRPC 客户端，没有任何存储依赖。下一个单元自然的方向是新增用户注册接口 `/user_register`，那会引入 MySQL 作为用户存储、新的 proto 契约（比如 `user.proto`），以及 GateServer 里第二个 gRPC 客户端。这是从「验证码」走向「用户体系」的第一步。

