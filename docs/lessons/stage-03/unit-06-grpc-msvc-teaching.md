# 阶段 03 教学单元 06：gRPC 和 Protocol Buffers 环境决策

日期：2026 年 10 月 22 日

分支：`stage/03-redis-grpc`

## 本单元目标

本单元使用本机现成的 MSVC gRPC 构建，建立独立的 C++ 验证码教学服务。它不接入 MinGW 版 GateServer，只验证 `.proto` 定义、代码生成、gRPC 服务端、同步客户端调用和跨进程错误传播。

## 教学工程

工程位于 `server/VarifyGrpcTeaching`，包含：

- `proto/varify.proto`：定义 `GetCodeRequest`、`GetCodeReply` 和 `VarifyService`。
- `src/server.cpp`：注册 `VarifyService::Service`，监听 `127.0.0.1:50051`。
- `src/client.cpp`：创建 channel 和 stub，发起一次同步 `GetCode` 调用。
- `CMakeLists.txt`：调用 `protoc.exe` 和 `grpc_cpp_plugin.exe`，再链接现有 MSVC Release 静态库。

服务端只保留两个业务结果：邮箱为空时返回 `error_code=1002`，其他邮箱返回成功。客户端区分两种错误：服务正常时读取 protobuf 响应；服务未启动时读取 `grpc::Status`，把 `14 (UNAVAILABLE)` 打印出来并返回退出码 `2`。

## 执行流程

构建时，CMake 的自定义命令执行：

```text
varify.proto
  -> protoc --cpp_out
  -> grpc_cpp_plugin --grpc_out
  -> varify.pb.cc/h 和 varify.grpc.pb.cc/h
  -> MSVC 编译和链接
```

服务端创建 `VarifyServiceImpl`，将它注册到 `grpc::ServerBuilder`，调用 `BuildAndStart()` 后进入 `Wait()`。`service` 对象由 `main` 持有到 `Wait()` 返回，服务退出时自动释放；客户端的 stub 由 `unique_ptr` 管理，RPC 返回后随进程结束释放。

## 本机依赖边界

本机实际使用：

- Visual Studio 18 2026、MSVC `19.50.35730.0`。
- CMake 的 `Visual Studio 18 2026` 生成器，目标架构 `x64`。
- `D:/cppsoft/grpc/visualpro/Release/grpc_cpp_plugin.exe`。
- `D:/cppsoft/grpc/visualpro/third_party/protobuf/Release/protoc.exe`。
- `D:/cppsoft/grpc/visualpro/Release` 和相关 `third_party` 目录中的 MSVC Release 静态库。

现有 gRPC CMake 导入配置的安装路径不完整：配置文件按 `visualpro/include` 和 `visualpro/lib` 查找，但本机头文件在 `D:/cppsoft/grpc/include`，库文件在 `D:/cppsoft/grpc/visualpro/Release`。因此本教学工程显式写入实际头文件目录，并收集 Release 静态库；这是当前机器的教学配置，不应复制为通用安装方案。

GateServer 仍使用 MinGW，不能链接这些 MSVC `.lib`。所以当前形成两个清晰边界：MinGW GateServer 已接入 Redis++；MSVC 教学工程独立验证 gRPC。没有把两个编译器的产物混在一个目标中。

## 实际构建和运行验证

构建命令：

```powershell
cmake -S server/VarifyGrpcTeaching -B .work/varify-grpc-build `
  -G "Visual Studio 18 2026" -A x64 `
  -DCMAKE_CONFIGURATION_TYPES=Release
cmake --build .work/varify-grpc-build --config Release --parallel 4
```

本机实际生成：

```text
.work/varify-grpc-build/Release/VarifyGrpcServer.exe
.work/varify-grpc-build/Release/VarifyGrpcClient.exe
```

运行结果：

- 服务运行时，客户端请求 `student@example.com` 返回 `accepted=true error_code=0`，退出码 `0`。
- 服务运行时，客户端使用 `--empty` 返回 `accepted=false error_code=1002`，退出码 `3`。
- 停止服务后，客户端返回 gRPC 状态 `14 (UNAVAILABLE)`，退出码 `2`。

构建过程有 gRPC 头文件中的弃用警告 `IdentityKeyCertPair`，没有编译或链接错误；该警告来自现有第三方库，不是教学工程新增代码。

## 设计取舍

本单元没有把验证码生成、Redis、SMTP 或 Qt 接入 gRPC 服务。这样可以单独观察 protobuf 字段、RPC 状态和进程生命周期，避免把多个服务故障混在一起；下一步如果确实需要，再讨论 GateServer 调用独立 VarifyServer 的边界。

本单元也没有加入异步 gRPC、线程池、超时封装或重试。当前目标是理解一次同步 unary RPC：客户端创建 `ClientContext`，调用 stub，检查 `Status`，再读取响应；并发和超时放到确有调用链需求时学习。

## 面试表达

可以这样说明本单元：

> 我用 `.proto` 定义验证码服务和消息，使用 `protoc` 生成 protobuf C++ 文件，使用 `grpc_cpp_plugin` 生成服务桩和客户端桩，再用 MSVC 链接独立服务端和客户端。业务错误通过正常 protobuf 响应返回，服务未启动则通过 gRPC `Status` 返回 `UNAVAILABLE`。由于 GateServer 使用 MinGW、现有 gRPC 库使用 MSVC，我把它们放在独立教学工程中，没有混用二进制工具链。

## 当前状态

本单元已完成：Protocol Buffers 定义、C++ 代码生成、MSVC gRPC 服务端、同步客户端、业务错误和服务不可用验证。尚未完成：GateServer 调用该服务、Node.js gRPC 服务、Redis 验证码写入服务和阶段三出口记录。
