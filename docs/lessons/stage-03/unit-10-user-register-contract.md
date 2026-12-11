# 教学单元 10：定义用户注册 gRPC 契约

日期：2026 年 10 月 24 日

分支：`stage/03-redis-grpc`

## 本单元目标

为注册功能定义独立的 Protocol Buffers 契约，并让 GateServer 与 VarifyGrpcTeaching 都能从项目共享的 `server/proto/user.proto` 生成、编译消息和 gRPC stub。本单元不实现 HTTP 注册路由、用户服务端处理函数或 MySQL 存储。

## 当前状态与问题

注册窗口已经收集用户名、邮箱、密码和确认密码，但提交按钮仍显示“注册逻辑待接入”。GateServer 当前只有验证码请求和校验路由，`varify.proto` 只负责验证码。注册数据属于用户领域，直接把注册 RPC 塞进 `VarifyService` 会混淆验证码和用户生命周期的职责。

因此先确定跨进程接口：网关以后将 HTTP JSON 转为 `RegisterRequest`，调用 `UserService.Register`，再把 `RegisterReply` 映射成 HTTP JSON。当前仅完成契约和代码生成，链路还没有接通。

## 契约设计

`RegisterRequest` 包含 `username`、`email`、`password` 和 `verification_code`。确认密码只用于客户端检查，两次输入一致后不需要重复发送。`RegisterReply` 用 `accepted` 表示业务是否成功，`error_code` 和 `message` 说明业务结果，`user_id` 用于成功创建后的用户标识。

每个 protobuf 字段的编号是序列化协议的一部分。字段改名可以保留编号继续兼容；删除字段时不能把编号直接分配给其他含义，应使用 `reserved` 保留已废弃的编号和名称。不同 message 的字段编号互不冲突。

验证码 RPC 与用户注册 RPC 分别放在 `varify.proto` 和 `user.proto`，让协议文件反映服务边界。它们仍由 `server/proto/` 统一管理，避免教学工程和 GateServer 各自维护一份契约。

## 代码变化

### `server/proto/user.proto`

`RegisterRequest` 表示调用方提交的一次注册请求。`username`、`email`、`password` 和 `verification_code` 分别承载用户名、邮箱、密码和验证码。确认密码只用于 UI 本地比较，不需要传到服务端，因为服务端无法从重复字段获得额外可信信息。

`RegisterReply` 表示服务端处理结果：`accepted` 给出成功与否，`error_code` 供客户端按业务分支处理，`message` 提供可读说明，`user_id` 预留给成功创建的用户标识。proto 只定义字段类型和编号，不会自动校验邮箱、验证验证码、哈希密码或写入数据库；这些行为必须由之后实现的服务端代码完成。当前 proto 也没有声明 `UserService` 服务端实现。

最后的 `service UserService` 声明 RPC 名称和请求/响应类型。`rpc Register(RegisterRequest) returns (RegisterReply)` 会让 gRPC 插件生成客户端 stub 和服务端基类。它只是接口声明：当前 GateServer 还没有创建并调用 `UserService` stub，也没有服务端覆盖 `Register` 方法。

### GateServer 的代码生成规则

GateServer 的 CMake 先把 `UUCHAT_PROTO_DIR` 指向 `server/proto/`，再分别记录 `varify.proto` 和 `user.proto` 的源文件路径。`UUCHAT_GENERATED_DIR` 指向项目根目录 `.work/generated/GateServer/`，因此 CMake 构建产生的文件不会散落到源码树。

`add_custom_command` 描述生成步骤：

```text
varify.proto + user.proto
  -> protoc --cpp_out          生成消息类 .pb.h/.pb.cc
  -> grpc_cpp_plugin --grpc_out 生成服务接口和 stub .grpc.pb.h/.grpc.pb.cc
  -> MSVC 编译生成的 .cc，并链接进 GateServer
```

`OUTPUT` 列出后续构建系统需要跟踪的生成文件；`COMMAND` 先创建输出目录，再调用 `protoc`，并通过 `--plugin` 指定 gRPC C++ 插件；`DEPENDS` 把两个 `.proto` 声明为输入依赖，因此契约文件修改后会重新生成代码。CMake 在 `add_executable(GateServer ...)` 中把 `.pb.cc` 和 `.grpc.pb.cc` 加入目标，意味着生成代码会被实际编译和链接，而不仅仅是生成在磁盘上。头文件由生成的 `.cc` 间接包含，构建系统仍通过 `OUTPUT` 跟踪它们。

当前 GateServer 已经生成并编译注册 RPC 的消息和 stub，但业务尚未调用它们。这个阶段这样做的价值是提前验证协议能够通过项目当前的 `protoc`、`grpc_cpp_plugin` 和 MSVC 工具链；下一阶段接入 RPC 时可以直接 include 生成头文件，不必同时排查契约和调用逻辑。

### protobuf include 顺序修正

GateServer 同时需要 gRPC/protobuf 头文件和 vcpkg 中的 nlohmann/json。最初把整个 vcpkg `include` 目录放在 gRPC 头文件目录之前，MSVC 因搜索顺序先找到 vcpkg 携带的 protobuf 头文件，生成代码检查发现它与生成代码版本不匹配而报错。调整后，gRPC 自带的 protobuf include 目录排在前面，vcpkg include 目录放在后面，`nlohmann/json.hpp` 仍能被找到，protobuf 则与当前 gRPC 库使用同一套头文件。

这项修正不是“路径越靠前越好”，而是同名头文件冲突时，include 搜索顺序会决定编译器实际使用哪份依赖。工程若继续扩大依赖，后续可把 JSON 头文件单独设为更窄的 include 路径；本单元保留当前工程已验证的最小调整。

### 单元 11 后的目录现状

单元 10 实施时，GateServer 和当时的 `VarifyGrpcTeaching` 都从共享目录生成两份 proto。单元 11 把生产服务迁到 `server/VarifyGrpcServer/`，随后按用户决定删除了整个教学工程。当前 `VarifyGrpcServer` 只生成它需要的 `varify.proto`；`user.proto` 仍由 GateServer 生成，直到用户服务端和调用端的实现目标确定后再扩展生成范围。

## 本机验证

2026 年 10 月 24 日执行：

```powershell
cmake --build .work/build/GateServer --config Release
cmake --build .work/build/VarifyGrpcTeaching --config Release
```

两条构建均成功。第一次 GateServer 构建因 protobuf include 版本冲突失败，修正 include 顺序后重建成功。构建输出仍有 gRPC 第三方头文件 `IdentityKeyCertPair` 弃用警告，不影响本单元结果。

## 尚未完成

GateServer 可以生成并编译 `UserService` 的消息与 stub，但没有调用该 stub，也没有注册 HTTP 路由；项目尚无用户服务端、注册数据表或密码哈希流程。原 `VarifyGrpcTeaching` 工程已在单元 11 删除，因此不再把它描述为当前待实现的服务端。生产 gRPC channel 的部署地址、传输安全和服务鉴权仍需在相应单元讨论。

面试时可以这样说明：“我把验证码服务和用户服务定义为独立 protobuf 契约。单元 10 当时让 GateServer 和教学工程从共享 proto 生成并编译代码，验证契约与工具链可用；注册 RPC 和数据库仍未接通。之后生产验证码服务迁入独立工程，教学工程也已删除，当前工程边界以单元 11 的状态为准。”
