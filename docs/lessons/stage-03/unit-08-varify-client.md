# 教学单元 08：用 VarifyClient 封装 gRPC 客户端

日期：2026 年 10 月 23 日

分支：`stage/03-redis-grpc`

## 本单元学什么

单元 07 决定让 GateServer 通过 MSVC 构建的 gRPC 调用 VarifyGrpcServer，本单元把决策落到代码：新增 `VarifyClient` 类，把同步 RPC 封装成和 `RedisStore` 一致风格的存储层接口，`LogicSystem` 里的验证码生成从本地随机数改为一次真实的跨服务调用。

## 设计决定

### 为什么新建一个类而不是在 LogicSystem 里直接调用

`LogicSystem::handle_get_verification_code` 原本调用 `make_verification_code()`（单元 05 之前的教学写法）生成验证码。改成 gRPC 调用涉及 stub 创建、请求组装、状态判断、错误转换，如果把这段逻辑内联在 handler 里，函数会继续膨胀，gRPC 类型也会泄漏到业务层。新建 `VarifyClient` 有三个好处：

- 和 `RedisStore` 一样，把第三方客户端隔离在独立类里，`LogicSystem` 只面对业务类型（`VarifyGetCodeResult`），不需要知道 `grpc::Channel`、`grpc::Stub` 这些类型。
- 错误转换集中在 `get_code` 一个方法里，handler 不用重复判断 `status.ok()`。
- 单元 06 的 `client.cpp` 是一次性教学代码（每次调用都新建 channel），`VarifyClient` 改为构造时保存地址、成员持有 channel 和 stub，复用连接，符合 `grpc-first-use.md` 里「channel 应该长期持有」的原则。

### 用 Pimpl 隔离 gRPC 头文件

`VarifyClient.h` 只前置声明 `struct Impl`，把 `std::shared_ptr<grpc::Channel>` 和 `std::unique_ptr<uuchat::varify::VarifyService::StubInterface>` 藏在 `VarifyClient.cpp`。这样 include `VarifyClient.h` 的文件（目前是 `LogicSystem.h`、`Server.h`、`main.cpp`）不会连带 include `varify.grpc.pb.h` 和 `grpcpp/grpcpp.h`，编译时间和错误传播范围都更小。这是 gRPC 项目里很常见的封装手法，值得单独记住。

### 两层错误的划分

沿用单元 06 的设计：`grpc::Status` 管传输层，`reply.error_code` 管业务层。

```text
get_code(email)
  -> status.ok() == false  -> VarifyClientError::failed + status.error_message()
  -> status.ok() == true   -> 把 accepted / error_code / message / code 逐字段拷出来
```

`LogicSystem` 拿到 `VarifyClientError::failed` 时返回 HTTP 503 + `storage_unavailable`；拿到 `accepted == false` 时用 `rpc_result.error_code` 转 HTTP 状态码。两层错误的处理逻辑和 RedisStore 一致，所以 handler 的结构保持了单元 05 已经形成的模式。

### proto 契约放在共享目录

本单元后期把 `varify.proto` 从 `VarifyGrpcTeaching/proto/` 移到 `server/proto/`，作为 GateServer 和 VarifyGrpcTeaching 共同指向的唯一契约。两边 CMake 都用 `--proto_path=server/proto` 重新生成，GateServer 的 `GetCodeReply` 里新增的 `code` 字段由服务端填写，客户端通过 `reply.code()` 读取。以后改 proto 只需要改 `server/proto/varify.proto` 一个文件。

## 代码变化

### `server/proto/varify.proto`

在 `GetCodeReply` 里新增字段：

```proto
message GetCodeReply {
  bool accepted = 1;
  int32 error_code = 2;
  string message = 3;
  string code = 4;   // 新增：服务端生成的验证码
}

service VarifyService {
  rpc GetCode(GetCodeRequest) returns (GetCodeReply);
}
```

字段编号 4 是新增的，1-3 保持原编号不变——protobuf 要求已上线字段编号不能改，新增字段从最大编号往后加。

### `server/VarifyGrpcTeaching/src/server.cpp`

`VarifyServiceImpl::GetCode` 在返回成功前生成验证码：

```cpp
reply->set_accepted(true);
reply->set_error_code(0);
reply->set_message("verification request accepted");
reply->set_code(make_verification_code());
return grpc::Status::OK;
```

`make_verification_code()` 用 `thread_local std::mt19937` + `uniform_int_distribution<int>(100000, 999999)`，和 GateServer 原来的实现一致，只是搬家到了服务端。

### `server/GateServer/include/VarifyClient.h` 和 `src/VarifyClient.cpp`

新增类：

```cpp
class VarifyClient final {
public:
    explicit VarifyClient(std::string server_address);
    ~VarifyClient();
    VarifyClient(const VarifyClient&) = delete;
    VarifyClient& operator=(const VarifyClient&) = delete;
    VarifyGetCodeResult get_code(std::string_view email);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
```

实现要点：

- `Impl` 在构造函数里同时创建 `grpc::Channel` 和 `Stub`，成员初始化顺序是 `channel` 在前、`stub` 在后，保证 stub 构造时 channel 已经可用。
- 构造函数接受 `std::string server_address`（默认值来自 `const.h` 的 `kVarifyServerAddress = "127.0.0.1:50051"`），地址是运行期参数而不是编译期常量，方便以后改成读配置。
- `get_code` 返回值类型 `VarifyGetCodeResult`，字段和 proto reply 一一对应，外加 `error` 枚举表示传输层是否成功。用结构体而不是 `std::optional<...>` 或异常，是为了和 `RedisGetResult` 的风格统一。

### `server/GateServer/src/LogicSystem.cpp`

`handle_get_verification_code` 的流程从「本地生成 → 写 Redis → 返回」改为：

```text
1. 校验 JSON 和邮箱（单元 01-03 已有逻辑）
2. varify_client_.get_code(email)      <- 新增的 gRPC 调用
3. 把返回的 code 写入 Redis（单元 04 的 RedisStore 不变）
4. 返回 JSON
```

`LogicSystem` 的构造函数签名从 `(redis_host, redis_port)` 变成 `(redis_host, redis_port, varify_server_address)`，多了一个依赖。`Server` 和 `main.cpp` 顺着多传一层，地址来自 `const.h::kVarifyServerAddress`。

### `server/GateServer/CMakeLists.txt`

两处新增：

- `add_custom_command` 用 protoc + `grpc_cpp_plugin` 从 `server/proto/varify.proto` 生成 `varify.pb.{h,cc}` 和 `varify.grpc.pb.{h,cc}` 到 `.work/generated/GateServer/`。
- `target_include_directories` 加上 gRPC 源码树的头文件路径，`target_link_libraries` 加上 `D:/cppsoft/grpc/visualpro/Release` 下的所有 `.lib`（用 `file(GLOB_RECURSE)` 过滤 `/Release/` 目录），以及 Windows 系统库 `ws2_32 crypt32 advapi32 iphlpapi user32 secur32 bcrypt rpcrt4`。

这套配置是从 `VarifyGrpcTeaching/CMakeLists.txt` 复制过来的，和单元 06 的 MSVC 链接方式一致。

## 运行验证

两台服务都起来后，HTTP 接口返回的验证码已经来自 VarifyGrpcServer：

```text
POST http://127.0.0.1:8080/get_varifycode
Body: {"email":"test@example.com"}

HTTP 200
{"code":"929846","email":"test@example.com","error":0,"expire_seconds":300,"msg":"verification code generated"}
```

`code` 字段是 gRPC 服务端随机生成的，说明调用链路真的走通了，不是 GateServer 本地生成。Redis 里也能看到对应的 key（`verification:test@example.com`，TTL 300 秒）。

验证 gRPC 服务未启动时的降级行为：停掉 VarifyGrpcServer 再调 HTTP，会看到 503 + `storage_unavailable`，而不是崩溃或悬挂——这是 `get_code` 返回 `VarifyClientError::failed` 后 handler 里的保护分支在工作。

## 常见问题

**Q：为什么 `get_code` 里的 `status.ok()` 为 true 但 `accepted` 是 false？**
A：这是单元 06 讲过的两层错误。传输成功不代表业务成功，服务端校验邮箱失败时 `status` 是 OK、`accepted` 是 false、`error_code` 是 1002。客户端两层都要检查。

**Q：`VarifyClient` 为什么删掉拷贝构造和赋值？**
A：`Impl` 里的 channel 和 stub 不是值语义，拷贝一个 `VarifyClient` 没有清晰含义（是复制连接还是共享连接？）。直接禁用拷贝，避免歧义。如果以后需要多处使用，可以改成传引用或者 `std::shared_ptr`，本单元保持最简单的所有权。

**Q：为什么不用异步 RPC（`CompletionQueue`）？**
A：GateServer 当前是单线程 io_context，HTTP handler 本身是同步执行的，引入异步 gRPC 会让线程模型复杂化。等以后 GateServer 用线程池处理请求时，再考虑把 `get_code` 改成异步版本（本单元保持同步）。异步 gRPC 是后续独立的教学主题。

**Q：proto 里 `code` 字段的字段编号为什么是 4 而不是 1？**
A：protobuf 字段编号一旦使用就不能复用或改语义，新增字段只能从已有最大编号往后加。1-3 已经被 `accepted`/`error_code`/`message` 占用，`code` 是新加的，所以是 4。这是 protobuf 兼容性演进的核心规则之一。

## 下一步

GateServer 现在依赖两个外部服务（Redis 和 VarifyGrpcServer），验证码申请链路已经完整。下一个单元自然的方向是把 `/verify_varifycode` 也改成走 gRPC，让 VarifyGrpcServer 接管校验和删除验证码，GateServer 只保留 HTTP 解析和转发。做完之后 GateServer 的 Redis 依赖可以彻底移除，业务边界会更清晰。

