# 教学单元 11：把生产验证码服务移出教学工程

日期：2026 年 10 月 24 日

分支：`stage/03-redis-grpc`

## 本单元目标

让 `server/VarifyGrpcServer/` 独立拥有验证码生产服务源码和构建，生产工程继续使用共享的 `server/proto/varify.proto`，构建文件和生成文件留在项目根目录 `.work/`。迁移时曾暂时保留 `server/VarifyGrpcTeaching/` 作为同步 gRPC 客户端演示；之后按用户决定删除整个教学工程，当前仓库不再包含该目录。

## 为什么拆分

此前 `VarifyGrpcTeaching/CMakeLists.txt` 同时构建 `VarifyGrpcServer` 和 `VarifyGrpcClient`。服务端实现依赖 Redis++，教学目录因此同时承担了生产代码和学习示例两种职责；目录名无法说明服务的正式归属，也容易让后续开发继续把生产实现放进教学工程。

拆分后，生产服务负责 gRPC 服务端、Redis 读写和服务进程。教学客户端曾用于创建 channel/stub、发送一次 RPC，并展示传输状态与业务错误；删除教学目录后，这个演示程序不再是仓库的可构建目标。proto 仍由 `server/proto/` 统一维护，生产实现不依赖教学目录。

## 改动与依赖

- 将 `src/server.cpp` 移到 `server/VarifyGrpcServer/src/server.cpp`，服务逻辑和错误码语义保持不变。
- 新增 `server/VarifyGrpcServer/CMakeLists.txt`，从共享 `varify.proto` 生成 C++ 文件，链接本机 MSVC gRPC 静态库与 vcpkg 的 `redis++::redis++`。Redis++ 目标通过 CMake 配置传递依赖 `hiredis::hiredis`。
- 生产服务构建后把 `redis++.dll` 和 `hiredis.dll` 复制到服务可执行文件目录，运行产物仍在 `.work/build/VarifyGrpcServer/Release/`。
- 拆分时，`server/VarifyGrpcTeaching/CMakeLists.txt` 曾收窄为只构建 `VarifyGrpcClient`；随后整个 `server/VarifyGrpcTeaching/` 被删除，因此当前仅保留独立生产工程。
- `user.proto` 由 GateServer 生成；验证码生产工程只生成它实际使用的 `varify.proto`。

## 概念与执行关系

`.proto` 描述双方共同遵守的消息与 RPC 方法；CMake 分别在两个工程中运行 `protoc` 和 `grpc_cpp_plugin`，把契约变为各自编译的 C++ 消息类型、客户端 stub 或服务端基类。生成源码属于构建产物，不提交到源码目录。

共享协议不意味着共享可执行文件或共享 CMake 工程。只要双方使用兼容的 proto 契约，就可以各自生成代码和构建。生产服务链接 Redis++；曾经的教学客户端不依赖 Redis。删除客户端目录后，当前仓库不再保留这项独立演示目标。

## 本机验证

2026 年 10 月 24 日，在 MSVC 19.50.35730.0 下执行：

```powershell
cmake -S server/VarifyGrpcServer -B .work/build/VarifyGrpcServer `
  -G "Visual Studio 18 2026" -A x64 -DCMAKE_CONFIGURATION_TYPES=Release
cmake --build .work/build/VarifyGrpcServer --config Release
```

生产工程配置和构建成功，生成 `.work/build/VarifyGrpcServer/Release/VarifyGrpcServer.exe`，并在输出目录复制 Redis++ 与 hiredis DLL。教学客户端构建成功及下述 RPC 冒烟验证，发生在删除其源码目录之前；删除后这些历史结果不能作为当前源码仍可构建的证明。

删除前，运行新服务并使用教学客户端向 `127.0.0.1:55051` 发送空邮箱请求，客户端输出 `accepted=false error_code=1002 message=email is empty` 并以预期退出码 `3` 结束。该业务分支在 Redis 操作之前返回，因此这次冒烟验证没有写 Redis。构建仍有 gRPC 第三方头文件 `IdentityKeyCertPair` 弃用警告，不影响结果。

## 当前边界

本单元只改变服务源码的归属、构建目标和教学目录的保留决策，没有更改验证码业务、Redis key/TTL、proto 字段或 GateServer 调用方式。验证码成功写入和校验仍由新目录中的生产服务处理；本次 RPC 冒烟只验证请求抵达服务并返回业务错误，未重复验证 Redis 成功读写链路。后续需要命令行 RPC 客户端时，应在明确教学需要后另建最小客户端目标，不应把生产服务重新放回教学目录。

面试时可以这样表达：“我把验证码 gRPC 服务端放进独立生产工程，并让它从共享 proto 生成代码、链接 Redis++ 与 gRPC。生产服务不依赖教学目录；曾经用于演示同步调用的客户端验证完成后已从仓库删除，避免保留当前没有维护需求的独立工程。”
