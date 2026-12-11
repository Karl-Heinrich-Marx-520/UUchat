# 从零理解这三个文件：gRPC 的"契约 → 服务端 → 客户端"三件套

先给一个全貌，再逐个拆。

## 一、大局观

三个文件其实是同一件事的三个视角，它们共享一份"契约"：

| 文件 | 角色 | 类比 |
|---|---|---|
| `varify.proto` | **契约 / IDL**（接口定义语言） | 一份双方签字的"API 说明书" |
| `VarifyGrpcServer.cc` | **服务端**：实现契约 | 餐厅后厨，按菜单做菜 |
| `VarifyGrpcClient.cc` | **客户端**：调用契约 | 顾客，按菜单点菜 |

关键点：**客户端和服务端从不直接共享 C++ 头文件，它们只共享 `.proto`**。`.proto` 经过 `protoc` 编译后，两边各自生成一套 C++ 代码（就是你上一条消息里那段 CMake 干的事）。因此语言无关——理论上服务端可以用 Go、客户端用 C++，只要 `.proto` 一样，照样能通话。这就是 gRPC 相比"手写 HTTP + JSON"最大的价值：**强类型、跨语言、序列化高效、代码自动生成**。

```
             varify.proto
            /            \
    protoc 编译         protoc 编译
          /                \
  varify.pb.h/cc        varify.pb.h/cc      ← 消息类（Request/Reply）
  varify.grpc.pb.h/cc   varify.grpc.pb.h/cc ← 桩代码（Stub/Service 基类）
        |                      |
   Server 程序             Client 程序
        \                    /
         \___ 网络（HTTP/2）__/
```

---

## 二、`.proto` 文件：契约

```proto
syntax = "proto3";          // 语法版本，proto3 里字段默认值规则和 proto2 不同
package uuchat.varify;      // 命名空间 → 生成 uuchat::varify 命名空间

message GetCodeRequest {
  string email = 1;         // 字段类型 名字 = 字段编号
}

message GetCodeReply {
  bool   accepted   = 1;
  int32  error_code = 2;
  string message    = 3;
}

service VarifyService {
  rpc GetCode(GetCodeRequest) returns (GetCodeReply);   // 一个 RPC 方法
}
```

几个必须理解的点：

**1. `message` = 结构体（DTO）**
`message` 编译后变成 C++ class，每个字段生成 `email()` getter 和 `set_email()` setter（你在两端代码里都看到了）。**序列化后是二进制**，不是 JSON——体积小、解析快，但人不可读（调试时可用 `protoc --decode` 或 `DebugString()`）。

**2. 字段编号 `= 1, = 2, = 3` 是协议的一部分，不是"默认值"**
它们决定二进制里字段的标签（tag）。**一旦上线就不能改、不能复用**。删字段要保留编号（`reserved 2;`），否则新旧版本会错位解析。这是 protobuf 兼容性演进的核心规则。

**3. proto3 没有"字段未设置"的概念（string 默认 `""`，int 默认 `0`，bool 默认 `false`）**
所以服务端判断"邮箱是否为空"用的是 `request->email().empty()`，而不是"是否 has_email"。若确实需要区分"没传"和"传了空串"，得用 `optional string email = 1;`（proto3 后期支持）。这一点直接影响你服务端第 1 步的写法。

**4. `package` 与生成文件名的关系**
`package uuchat.varify;` → C++ 命名空间 `uuchat::varify`。
`varify.proto` → 生成 `varify.pb.h/cc` 和 `varify.grpc.pb.h/cc`。文件名取自 proto 文件名，**跟你 `--cpp_out`/`--grpc_out` 的目录拼接**（这就是我上一条说"产物路径要和 protoc 实际行为一致"的原因）。

**5. `service` 是"方法集合"**
`rpc GetCode(...) returns (...)` 声明了一个**一元 RPC（unary）**：一请求一响应。gRPC 其实还支持三种流式（server-streaming / client-streaming / bidirectional），你这个是最常见的一种，先把 unary 吃透就行。

---

## 三、protoc 到底生成了什么？

理解生成的代码，两端的 C++ 才看得懂。

对 `service VarifyService`，`--grpc_out` 生成两个关键类（在 `varify.grpc.pb.h` 里）：

### 1. `VarifyService::Service` —— 给服务端继承的**基类**

```cpp
class VarifyService::Service {
  virtual ::grpc::Status GetCode(::grpc::ServerContext*,
                                 const GetCodeRequest*,
                                 GetCodeReply*) {
    return ::grpc::Status(::grpc::UNIMPLEMENTED, "");   // 默认未实现
  }
  // ... 内部还有 GetCode 的"桩方法"，框架靠它分发
};
```

你服务端 `class VarifyServiceImpl final : public Service` 就是**重写这个虚函数**。所以 `GetCode` 的签名（三个参数）是**由框架定死的**，你不能改参数顺序或类型。

### 2. `VarifyService::Stub` —— 给客户端用的**调用代理**

```cpp
class VarifyService::Stub {
  ::grpc::Status GetCode(::grpc::ClientContext*, const GetCodeRequest&,
                         GetCodeReply*);
};
```

你客户端 `stub->GetCode(&context, request, &reply)` 调的就是它。你**没有也不需要**自己实现 Stub——它内部已经把"序列化请求 → 走 HTTP/2 → 等响应 → 反序列化 → 填 `reply`"全干完了。

> **`NewStub`** 是工厂方法：`VarifyService::NewStub(channel)` 返回一个 `unique_ptr<Stub>`，把网络通道 `channel` 注入进去。

**这就是两端"看不见的胶水"**：你只写业务逻辑，序列化和网络传输完全由生成的 Stub + gRPC 运行时负责。

---

## 四、服务端逐段

```cpp
class VarifyServiceImpl final : public Service {   // ① 继承生成的基类
public:
    grpc::Status GetCode(grpc::ServerContext*,      // ② 签名固定：context 不用可省略名字
                         const Request* request,    //   框架已反序列化好的请求
                         Reply* reply) override {   //   由你填充的响应
        if (request->email().empty()) {
            reply->set_accepted(false);
            reply->set_error_code(1002);            // ③ 业务错误写进 reply
            reply->set_message("email is empty");
            return grpc::Status::OK;                //   但 RPC 本身是"成功"的
        }
        reply->set_accepted(true);
        reply->set_error_code(0);
        reply->set_message("verification request accepted");
        return grpc::Status::OK;
    }
};
```

**① `final` + 继承基类**：框架在 `RegisterService` 时拿到的是**基类指针**，但通过虚函数表能调用到你的实现——这是整个分发的关键（见第六节时序）。

**② 三个参数是"契约"的一部分**：
- `ServerContext*`：本次调用的元数据（客户端地址、超时、metadata 等），不用可以省名字。
- `const Request*`：**框架已经替你反序列化好了**，只读。
- `Reply*`：你要填的响应，框架会负责序列化并回传。

**③ 关键的"错误分层"设计（重点）**：这里有两个独立的"错误通道"——

| 层次 | 载体 | 含义 | 客户端怎么处理 |
|---|---|---|---|
| **RPC / 传输层** | `grpc::Status` | 服务挂了、超时、网络断、方法未实现 | `status.ok() == false`，是"调用根本没成功" |
| **业务层** | `Reply.error_code` | 邮箱为空、验证码错误、频率超限 | `status.ok() == true` 但 `accepted == false` |

本单元选择**业务错误返回 `grpc::Status::OK`**，把原因放进 `reply`。这样好处是客户端拿到的是一份结构化的 `GetCodeReply`（有 `error_code` 和 `message`），能做精细处理。另一种风格是把业务错误映射成 `grpc::Status(grpc::INVALID_ARGUMENT, "email is empty")`，但那样就丢掉了 `Reply` 里的结构化字段。两种做法都合法，**团队内保持一致就行**——你这份代码的风格是"RPC 状态只表达传输成败"，很清晰。

**主函数**：
```cpp
VarifyServiceImpl service;                                  // 生命周期：必须在 Wait 期间存活
grpc::ServerBuilder builder;
builder.AddListeningPort(address, grpc::InsecureServerCredentials());  // 明文，教学用
builder.RegisterService(&service);                          // 传入基类指针
auto server = builder.BuildAndStart();                      // 失败返回 nullptr
if (!server) { ... return 1; }
std::cout << ... ;
server->Wait();                                             // 阻塞直到进程被信号终止
```

**`InsecureServerCredentials()` 是教学用的明文通道**。生产环境一定换成 `grpc::SslServerCredentials(...)` / TLS，否则验证码在网络上裸奔。

**析构顺序**：`service` 先声明、`server` 后声明，函数返回时**逆序析构**（`server` 先销毁，`service` 后销毁）——这正是安全的顺序，因为 server 可能在析构时还会访问 service。代码注释特意写了"服务对象由 main 持有到 Wait 返回"，就是在提醒这一点。

---

## 五、客户端逐段

```cpp
// ① 造通道：一个 channel 到"某个地址"，可被多个 stub 复用
auto channel = grpc::CreateChannel(address, grpc::InsecureChannelCredentials());

// ② 造 stub：把 channel 注入
auto stub = uuchat::varify::VarifyService::NewStub(channel);

// ③ 组装请求
grpc::ClientContext context;                 // 每次调用一个（可设超时、metadata、取消）
uuchat::varify::GetCodeRequest request;
request.set_email(email);
uuchat::varify::GetCodeReply reply;

// ④ 同步调用：阻塞直到响应返回或失败
const grpc::Status status = stub->GetCode(&context, request, &reply);
```

**`Channel` vs `Stub` 的区别（常见困惑点）**：
- **Channel** 是"一条到服务端的连接"，开销大，**应该长期持有、复用**（建连、HTTP/2 多路复用都在这一层）。
- **Stub** 是"某 service 的调用代理"，很轻量，**每次调用都可以新建**（`NewStub` 基本零成本）。
- 你这里每次都 `CreateChannel` 是**教学/单次调用**的写法；如果是高频调用的程序，应该把 channel 提到外层复用，否则每次调用都重新建连，性能会很差。

**`ClientContext` 要每次调用新建**，因为它承载"本次调用"的状态（deadline、cancel、metadata）。如果设超时：
```cpp
context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(3));
```

**参数风格不对称**：客户端 `const GetCodeRequest&`（引用），服务端 `const GetCodeRequest*`（指针）。这是 gRPC 生成的 API 固定风格，习惯就好——别试图统一。

**结果判断**：
```cpp
if (!status.ok()) {
    std::cerr << "RPC failed: " << status.error_code() << ' ' << status.error_message() << '\n';
    return 2;                       // 退出码 2 = 传输层失败
}
std::cout << ... << reply.accepted() << ...;
return reply.accepted() ? 0 : 3;    // 退出码 3 = 业务失败，0 = 成功
```

退出码 `0/2/3` 的约定很好，方便 shell 脚本判断。

**关于 `--empty` 的解析**：
```cpp
const bool empty_email = argc >= 3 && std::string(argv[2]) == "--empty";
const std::string email = empty_email ? std::string{}
                        : (argc >= 3 ? argv[2] : "student@example.com");
```
逻辑本身对：`--empty` 时发空串，否则 `argv[2]` 当邮箱，都没传就用默认值。但注意**这是"把 flag 塞进位置参数"的简写**，真实 CLI 建议用 proper argument 解析（或者干脆两个独立子命令）。教学没问题。

---

## 六、一次调用到底发生了什么（协作时序）

这是你最想要的"它们如何配合"。以 `./client 127.0.0.1:50051 student@example.com` 为例：

```
Client 进程                                          Server 进程
-----------                                          -----------
1. CreateChannel("127.0.0.1:50051")
2. NewStub(channel)
3. 填 request.set_email(...)
4. stub->GetCode(&ctx, req, &reply)
      │
      ├─[A] Stub 把 req 序列化成 protobuf 二进制
      ├─[B] 打包成 HTTP/2 的 HEADERS + DATA 帧
      │      （:method=POST, :path=/uuchat.varify.VarifyService/GetCode,
      │        content-type=application/grpc）
      │
      └────────────── 网络 ──────────────────────────►  gRPC 框架（C++ core）
                                                           │
                                                       [C] 反序列化 req
                                                       [D] 按 path 查方法表，
                                                           找到已注册 service 的
                                                           GetCode 桩方法
                                                       [E] 通过虚函数调用
                                                           VarifyServiceImpl::GetCode
                                                       [F] 你的业务代码填 reply
                                                       [G] 把 Status::OK + reply
                                                           序列化回 HTTP/2
      ◄────────────── 网络 ─────────────────────────────┘
      │
5. Stub 反序列化到 reply
6. 返回 status 给 main
7. main 读 reply.accepted()/error_code()/message()
```

几个关键环节展开：

- **[D] 方法路由靠路径字符串**：`/package.Service/Method` = `/uuchat.varify.VarifyService/GetCode`。这就是为什么 **`package` 和 `service` 名改了会导致客户端和服务端对不上**——路径变了，服务端找不到方法，客户端收到 `UNIMPLEMENTED`。
- **[E] 虚函数分派**：`RegisterService(&service)` 传入的是 `Service*` 基类指针，但框架内部存的是这个对象的方法表，调用时能派发到你 `final` 类的 override。这也是为什么**签名必须一字不差**（包括 const、指针 vs 引用），否则就是重载而不是 override，默认实现 `UNIMPLEMENTED` 就会被调用。
- **序列化在两端各自发生**：客户端 stub 序列化请求，服务端框架反序列化；服务端序列化响应，客户端 stub 反序列化。**你手写的 C++ 从没碰过字节流**——这是 gRPC 的核心"省心"点。
- **HTTP/2 多路复用**：同一个 channel 上可以并发多个调用，互不阻塞（同一连接上多 stream）。这是相比 HTTP/1.1 手写 JSON API 的性能优势之一。

---

## 七、把你前面那个 HTTP handler 串起来看

你上一条消息里的 `LogicSystem::handle_get_verification_code` 是 **HTTP 入口**（给浏览器/App 的 REST API），而这三个文件是 **gRPC 内部服务**（给内部模块调用）。它们的**业务语义是一样的**：校验邮箱 → 生成验证码 → 存 Redis →（未来）发邮件。

真实系统里常见的两种架构：

```
方案 A（HTTP 网关 + 内部 gRPC）：
  Browser ──HTTP/JSON──► API Gateway ──gRPC──► VarifyService ──► Redis/SMTP

方案 B（纯 HTTP）：
  Browser ──HTTP/JSON──► LogicSystem ──► Redis/SMTP
```

你现在两套代码都有，但**还没接起来**（服务端注释明说"本单元不连接 Redis 或 SMTP"）。后续自然的演进是：把 `VarifyServiceImpl::GetCode` 里的业务逻辑换成调用 `redis_store_.set(...)` 和发邮件，然后让 HTTP 网关去调这个 gRPC 服务；或者干脆 gRPC 就是内部微服务，HTTP 只是它的一个前端。**两个"错误分层"的设计要对齐**：HTTP 那边用 `ErrorCode` 枚举 + HTTP 状态码，gRPC 这边用 `reply.error_code` + `Status`，建议把业务错误码定义成一份共享常量，避免两边各写一套。

---

## 八、一句话总结

- **`.proto` 是唯一的真相来源**：定义数据（`message`）和行为（`service`）。
- **protoc 生成两样东西**：给服务端继承的 `Service` 基类（重写 `GetCode`），给客户端用的 `Stub`（调 `GetCode` 就发网络请求）。
- **两端不共享 C++ 代码，只共享 `.proto`**；序列化、路由、HTTP/2 全由框架负责，你只写业务逻辑。
- **两个错误层要分清**：`grpc::Status` 管"调用成不成"，`reply.error_code` 管"业务对不对"，客户端两层都要检查。