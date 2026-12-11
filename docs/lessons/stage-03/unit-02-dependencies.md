# 阶段 03 教学单元 02：Redis++ 与 gRPC 工具链环境

日期：2026 年 10 月 21 日

分支：`stage/03-redis-grpc`

## 本单元学什么

本单元只解决第三方依赖环境，不修改 GateServer 的业务代码。目标是区分“vcpkg 已安装”“CMake 能找到”“编译器能链接”和“程序能连接服务”这 4 个层次，并确认 Protocol Buffers 与 gRPC C++ 插件能够完成代码生成。

## 当前环境结果

Redis 服务已安装并运行在 `127.0.0.1:6379`，本机执行 `redis-cli ping` 实际返回 `PONG`。vcpkg 中已安装以下 MinGW 静态包：

```text
hiredis:x64-mingw-static       1.3.0
redis-plus-plus:x64-mingw-static 1.3.15
```

本机还具备 `CMake 4.3.3`、MinGW g++ `15.2.0`、`protoc 33.4`、Node.js `24.19.0` 和 npm `11.17.0`。这些版本是本机命令实际输出，不代表项目已经接入 Node.js 或 gRPC 服务。

## 为什么需要最小验证程序

仅看到 `include/sw/redis++`、`libredis++_static.a` 或 CMake 配置文件，只能说明文件已下载。真正的依赖闭环必须经过头文件编译、CMake target 解析、静态库链接和运行时访问 Redis；因此临时程序执行了 `set`、`get`、`del`，并确认输出 `redis-plus-plus set/get/del ok`。

验证程序位于 `.work/dependency-check/redispp`，不属于项目源码，也不提交到 Git。它使用 `find_package(redis++ CONFIG REQUIRED)` 和 `redis++::redis++_static`，另外显式查找 `hiredis`，因为当前 vcpkg 包的配置文件位于：

```text
D:/cppsoft/vcpkg/installed/x64-mingw-static/share/redis++
D:/cppsoft/vcpkg/installed/x64-mingw-static/share/hiredis
```

当前 MinGW 静态 hiredis 目标没有自动传递 `winpthread`。链接时如果只写 Redis++，会出现 `undefined reference to clock_gettime64`；把 `hiredis::hiredis` 和 `winpthread` 显式放入最终链接后，程序能够成功构建并运行。这是静态库依赖声明和链接顺序问题，不是 Redis 服务故障。

## 实际验证命令

```powershell
cmake -S .work/dependency-check/redispp `
  -B .work/dependency-check/redispp/build `
  -G "MinGW Makefiles" `
  -DCMAKE_BUILD_TYPE=Release `
  -Dredis++_DIR=D:/cppsoft/vcpkg/installed/x64-mingw-static/share/redis++ `
  -Dhiredis_DIR=D:/cppsoft/vcpkg/installed/x64-mingw-static/share/hiredis

cmake --build .work/dependency-check/redispp/build --parallel 4
.work/dependency-check/redispp/build/redispp_dependency_check.exe
```

本机实际结果是配置成功、编译成功、链接成功，并打印：

```text
redis-plus-plus set/get/del ok
```

## Protocol Buffers 和 gRPC 代码生成

临时文件 `.work/dependency-check/proto/varify.proto` 定义了 `GetCodeRequest`、`GetCodeReply` 和 `VarifyService`。使用现有的 `protoc.exe` 和 `grpc_cpp_plugin.exe` 后，实际生成了：

```text
varify.pb.h
varify.pb.cc
varify.grpc.pb.h
varify.grpc.pb.cc
```

这证明 `.proto` 语法、Protocol Buffers 编译器和 gRPC C++ 代码生成插件可以工作。它还没有证明当前 MinGW GateServer 可以链接 gRPC 运行库，因为本机现有的 gRPC 构建位于 `D:/cppsoft/grpc/visualpro`，是 Visual Studio 18 2026、MSVC、x64 产物；它和当前 GateServer 使用的 MinGW 工具链不兼容。

因此本单元没有把 MSVC 的 `grpc.lib`、`grpc++.lib` 强行接入 GateServer，也没有为了凑技术栈继续下载完整的 MinGW gRPC 依赖。gRPC 运行库接入需要在工具链统一后重新验证，或者单独建立 MSVC 的 gRPC 教学工程。

## 设计决定和边界

- Redis++ 已具备当前阶段接入条件，但本单元不替换已经提交的手写 `RedisStore`。
- `.proto` 代码生成已验证，但没有建立 VarifyServer、客户端调用、超时或错误映射。
- Node.js 已安装，但项目尚未安装 `@grpc/grpc-js` 和 `@grpc/proto-loader`，也没有 Node.js 服务代码。
- 未安装 Redis 密码、SMTP 凭据或其他敏感配置；验证使用本机无密码 Redis。
- 临时验证文件全部放在 `.work`，项目 Git 只提交本教学文档。

这样处理是为了先保证现有验证码 HTTP 接口行为稳定，再决定是否用 Redis++ 替换手写 RESP2 访问。Redis++ 能减少协议编码代码，但也会增加库、工具链和链接配置；当前阶段需要先让这个取舍有可运行证据。

## 面试表达

可以这样说明本单元：

> 我没有把“依赖包已安装”当成“项目可用”，而是用 MinGW 和 CMake 做了一个最小 Redis++ 程序，实际完成了静态链接并访问本机 Redis。过程中发现 hiredis 的 MinGW 静态目标没有传递 winpthread，最终链接缺少 clock_gettime64；显式补齐 hiredis 和 winpthread 后验证通过。gRPC 方面，我已经验证 proto 到 C++ 文件的生成链路，但现有 gRPC 库是 MSVC 构建，不能直接链接当前 MinGW GateServer，所以暂不接入运行时库。

## 本单元验收

本机已验证：

- Redis 服务可用，`redis-cli ping` 返回 `PONG`。
- Redis++ 和 hiredis 的头文件、CMake 配置、静态库可被当前 MinGW 工具链使用。
- Redis++ 程序实际完成 `set/get/del`。
- `protoc` 和 `grpc_cpp_plugin` 实际生成 4 个 C++ 文件。

尚未验证：

- GateServer 使用 Redis++ 替换手写 `RedisStore`。
- gRPC C++ 服务端、客户端、超时和跨进程错误传播。
- Node.js gRPC 服务及 Qt 到服务端的完整链路。

本单元完成后停在环境边界，下一单元需要用户先理解并确认“安装、链接、运行、代码生成”之间的区别，再决定是否替换 `RedisStore`。
