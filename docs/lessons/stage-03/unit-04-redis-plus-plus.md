# 阶段 03 教学单元 04：用 Redis++ 替换手写 RESP2

日期：2026 年 10 月 21 日

分支：`stage/03-redis-grpc`

## 本单元学什么

本单元把 `RedisStore` 的 Redis 访问实现从手写 RESP2 改为 Redis++。重点是第三方 C++ 客户端的 API、连接池对象生命周期、异常分类、TTL 参数传递和 CMake 静态链接；HTTP 接口和 `LogicSystem` 的业务错误码保持不变。

## 改动前的问题

旧版 `RedisStore` 使用 Boost.Asio 手动完成 Redis TCP 连接、RESP2 命令编码和响应解析。它适合学习协议格式，但业务代码需要维护连接、读写、bulk response 和 CRLF 处理；当目标转向验证码业务时，这些协议细节已经成为存储层的主要噪声。

## 设计决定

`RedisStore` 保留原有 3 个业务方法：`set`、`get` 和 `erase`。因此 `LogicSystem` 不需要知道 Redis++ 的类型，HTTP 层也不需要随着第三方库变化而修改。

Redis++ 客户端作为 `RedisStore` 的成员保存：

```text
LogicSystem
  -> RedisStore
       -> sw::redis::Redis
            -> 默认大小为 1 的连接池
                 -> Redis
```

Redis++ 的 URI 构造只保存连接配置，第一次执行命令时建立连接。当前单线程 GateServer 中，一个 `RedisStore` 对应一个 Redis++ 客户端和一个连接池连接；`RedisStore` 销毁时客户端和连接池自动释放，没有新增全局状态或共享指针所有权。

## 代码变化

### `RedisStore.h`

- 引入 `sw/redis++/redis++.h`。
- 删除 Boost.Asio、RESP2 缓冲区和手写命令相关类型。
- 保留 `RedisStoreError`、`RedisGetResult` 和 3 个业务方法，避免影响 `LogicSystem`。

### `RedisStore.cpp`

- `set()` 调用 Redis++ 的 `set(key, value, std::chrono::seconds(ttl))`，由 Redis++ 发送带 TTL 的 SET 命令。
- `get()` 使用 Redis++ 的 `OptionalString`，空值表示 key 不存在或已经过期。
- `erase()` 调用 Redis++ 的 `del()`，删除数量为 0 仍视为命令执行成功，因为 Redis 命令本身已经正常完成。
- 捕获 `sw::redis::IoError` 并映射为 `connection_failed`；其他 `sw::redis::Error` 映射为 `command_failed`。

### `CMakeLists.txt`

- 增加 `hiredis` 和 `redis++` CMake 包路径。
- 链接 `redis++::redis++_static` 和 `hiredis::hiredis`。
- MinGW 静态链接额外链接 `winpthread`，解决 hiredis 使用的 `clock_gettime64` 符号。

## 执行和错误传播

生成验证码时，`LogicSystem` 调用 `RedisStore::set()`。Redis++ 成功写入后，业务层返回验证码；发生连接或 IO 错误时，`RedisStore` 返回 `connection_failed`，业务层记录日志并返回 HTTP 503、错误码 `1004`。

校验验证码时，`get()` 的空 `OptionalString` 对应“没有生成过或已经过期”，业务层返回 `1006`；找到值后比较验证码，成功再调用 `erase()` 实现一次性消费。Redis++ 抛出的命令错误不会暴露给客户端，只会转成已有的存储不可用响应。

## 构建配置

当前 vcpkg 包的 CMake 配置目录是：

```text
D:/cppsoft/vcpkg/installed/x64-mingw-static/share/redis++
D:/cppsoft/vcpkg/installed/x64-mingw-static/share/hiredis
```

项目通过 `UUCHAT_REDIS_PLUS_PLUS_DIR` 和 `UUCHAT_HIREDIS_DIR` 提供可覆盖的 CMake 路径。这样默认配置能直接使用当前机器的 MinGW 包，同时保留在其他机器上替换依赖目录的入口。

## 最小验证

本机使用 MinGW g++ `15.2.0` 和 CMake `4.3.3` 构建：

```powershell
cmake -S server/GateServer -B .work/gate-build -G "MinGW Makefiles" `
  -DCMAKE_CXX_COMPILER=C:/mingw64/bin/g++.exe
cmake --build .work/gate-build --parallel 4
```

构建实际成功，目标为 `GateServer.exe`。运行验证使用 GateServer 端口 `18084` 和 Redis `6379`；Redis 不可用验证使用 GateServer 端口 `18085` 和未监听的 Redis 端口 `6390`。

| 场景 | 实际结果 |
|---|---|
| `GET /health` | `error: 0` |
| 生成验证码 | `error: 0` |
| 生成后 Redis TTL | `300` 秒 |
| 错误验证码 | `error: 1005` |
| 正确验证码 | `error: 0` |
| 重复消费 | `error: 1006` |
| Redis 不可用 | `error: 1004` |

测试结束后 GateServer 进程已停止，临时脚本和请求文件仍位于 `.work`，没有加入项目 Git。

## 没有采用的方案

本单元没有增加连接池配置、重试、异步 Redis 客户端或配置框架。Redis++ 内部已经提供默认单连接池，当前单线程教学项目只需要理解客户端对象和异常边界；连接池大小、超时和重试策略等内容留到确实出现并发或部署需求时再处理。

本单元也没有改动 `LogicSystem`、HTTP 路由、Qt 客户端或 gRPC。这样可以把“替换存储客户端”和“改变业务协议”分开验证。

## 面试表达

可以这样说明本单元：

> 我保留了验证码存储层的 `set/get/del` 接口，只把内部的手写 RESP2 改为 Redis++。写入时直接传入 `std::chrono::seconds`，由 Redis++ 发送带 TTL 的命令；读取用 `OptionalString` 区分 key 不存在；异常按 `IoError` 和其他 Redis 错误映射到存储层，再由 GateServer 返回统一的 503。这样减少了协议解析代码，同时没有把第三方库类型扩散到 HTTP 业务层。

## 本单元结束条件

Redis++ 已接入 GateServer，构建、TTL、验证码校验、一次性消费和 Redis 不可用均已实际验证。下一步应评估 gRPC/Node.js 是否有足够学习收益，再决定建立独立的验证码服务调用链；不直接把 gRPC 和 Redis++ 替换混在同一个改动中。
