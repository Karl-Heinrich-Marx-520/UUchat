# 教学单元 07：GateServer 接入 VarifyGrpcServer 的前置决策

日期：2026 年 10 月 23 日

分支：`stage/03-redis-grpc`

## 本单元目标

单元 06 完成了独立的 MSVC gRPC 教学服务，但 GateServer 还没有真正发出 RPC。本单元只做一件事：确认 GateServer 调用 VarifyGrpcServer 需要满足的工具链条件，并选定一条路径，为下一个单元的实际接入做准备。本单元不改代码。

## 概念

GateServer 目前使用 MinGW g++ 构建，依赖 MinGW 版 Boost。单元 06 的 gRPC 和 protobuf 是 MSVC Release 静态库。MSVC 和 MinGW 的 C++ 运行时、名字修饰和标准库实现不同，MSVC 的 `.lib` 不能被 MinGW 直接链接，反过来也一样。这是 ABI 边界，不是代码写法问题。

接入后的调用路径是：

```text
HTTP 客户端
  -> GateServer
  -> gRPC 客户端 stub
  -> VarifyGrpcServer
  -> GetCodeReply
  -> GateServer 写 Redis 并返回 JSON
```

错误分两层：`grpc::Status` 表示 RPC 是否成功，服务未启动时是 `UNAVAILABLE`，GateServer 会转换成已有的 `storage_unavailable` JSON；`reply.error_code` 表示业务结果，GateServer 读到失败时转成对应的 HTTP 业务错误。

## 三条可行路径

### 路径 A：GateServer 改用 MSVC 构建

需要确认本机 MSVC 版 Boost 和其他依赖可用。优点是 gRPC 库直接复用单元 06 的成果，链接最简单；缺点是 GateServer 现有 MinGW 构建流程要整体迁移，Boost 安装方式需要先核实。

### 路径 B：用 MinGW 构建 gRPC 和 protobuf

GateServer 保持现状，gRPC 换成 MinGW 版本。优点是 GateServer 不动；缺点是 gRPC 源码用 MinGW 构建耗时长，可能遇到 BoringSSL 或 Abseil 的兼容问题，且单元 06 的 MSVC 成果会被闲置。

### 路径 C：暂不接入 RPC，保持独立教学服务

把单元 06 的结论记录进阶段出口，GateServer 继续走 HTTP + Redis，gRPC 知识保留为面试储备。优点是阶段三能尽快收口；缺点是丢失一次真实的跨服务调用练习。

## 决策待定

三条路径都成立，选择取决于两个还没核实的事实：本机是否有 MSVC 版 Boost，以及是否愿意花时间用 MinGW 构建 gRPC。这两个事实确认后才能定下一单元的验收条件。

## 验收条件

本单元的验收标准：

- 工具链边界和三条路径已记录。
- 选定路径后，下一单元文档会写明具体改动和运行验证步骤。

## 当前状态

本单元完成边界记录，等待选定路径后进入实际接入。
