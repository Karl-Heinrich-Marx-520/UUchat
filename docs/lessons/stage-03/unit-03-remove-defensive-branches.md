# 阶段 03 教学单元 03：删除 Redis 链路中的防御式分支

日期：2026 年 10 月 21 日

分支：`stage/03-redis-grpc`

## 本单元学什么

本单元学习如何区分“业务必须处理的错误”和“为了假设所有外部状态都可能损坏而增加的防御代码”。重构目标是让验证码链路突出主流程：连接 Redis、发送命令、读取 Redis 约定的响应，并把真实的连接或命令失败映射为已有的 `1004`。

## 改动前的问题

旧版 `RedisStore` 同时维护 `connection_failed`、`command_failed` 和 `protocol_error`，还限制 Redis 响应最大为 4096 字节，并对空响应、首字符、bulk terminator 和数字解析失败分别设置兜底分支。这些分支没有对应当前项目的可复现验收场景；当前验证码值只有 6 位，Redis 是受控依赖，教学重点是 RESP2 的正常读取和 Redis 故障传播。

`LogicSystem` 的判断不能全部删除。非法 JSON、非法邮箱、非法验证码、Redis 不可用、验证码不存在、验证码不匹配和一次性消费，都是客户端可以实际触发并且接口已经定义的行为；本单元只合并重复的 Redis 错误响应，不隐藏这些业务分支。

## 代码变化

### `RedisStore`

- 删除 `protocol_error`，当前存储层只区分连接失败和命令失败。
- 删除 `kMaxRedisResponseBytes`，不在当前学习目标中加入响应大小策略。
- 删除空响应、bulk terminator 和响应格式的重复兜底；按照 Redis 对 `SET`、`GET`、`DEL` 的约定读取响应。
- 保留连接解析失败、socket 连接失败、写失败和读失败，因为这些都能通过 Redis 端口不可用实际触发。
- 保留 Redis 命令错误响应，例如 `-ERR`，并把它归入 `command_failed`。

`RedisStore` 仍然每次操作创建一个同步短连接。socket、resolver、streambuf 和命令字符串都是操作函数的局部对象，函数返回后自动释放；`RedisStore` 只保留 Redis 地址和自己的 `io_context`，没有新增全局状态或共享所有权。

### `LogicSystem`

新增 `set_storage_unavailable()`，统一记录 `SET`、`GET`、`DEL` 的服务端日志并生成 HTTP 503。邮箱和验证码校验仍然保留，因为它们是接口输入契约，而不是理论上的防御分支。

### 未修改的类

`HttpConnection` 的请求体上限、未知方法、未知路由、异步读写错误和 30 秒超时属于 HTTP 网关的真实行为。`Server` 的 stopped 状态和 `operation_aborted` 处理属于 accept 生命周期；删除这些判断会改变 Ctrl+C 退出或监听器关闭行为，因此本单元没有修改它们。

## 构建和验证

重构后使用当前项目命令重新构建：

```powershell
cmake -S server/GateServer -B .work/gate-build -G "MinGW Makefiles" `
  -DCMAKE_CXX_COMPILER=C:/mingw64/bin/g++.exe
cmake --build .work/gate-build --parallel 4
```

本机实际构建成功，目标为 `GateServer.exe`，`git diff --check` 没有发现空白错误。

HTTP 回归结果：

| 场景 | 实际结果 |
|---|---|
| `GET /health` | `error: 0` |
| 生成验证码 | `error: 0`，返回 6 位验证码和 `expire_seconds: 300` |
| 错误验证码 | `error: 1005` |
| 正确验证码 | `error: 0` |
| 重复消费 | `error: 1006` |
| 非法 JSON | `error: 1001` |
| Redis 端口不可用 | `error: 1004` |

验证使用 GateServer 端口 `18084`、Redis 正常端口 `6379`；Redis 不可用测试使用 GateServer 端口 `18085`、未监听的 Redis 端口 `6390`。测试结束后两个 GateServer 进程都已停止，临时脚本和请求文件保存在 `.work`。

## 设计取舍

本次重构没有改用 Redis++，也没有引入新的错误层、连接池或异步 Redis 客户端。原因是当前教学目标是先把“哪些分支必须存在”讲清楚；在 Redis++ 替换单元中，再单独比较手写 RESP2 和第三方客户端的代码量、错误模型与工具链成本。

删除协议兜底意味着 Redis 服务端必须遵守 RESP2 约定；如果未来需要面对不受控代理、协议版本协商或恶意 Redis 端点，再为那个真实场景增加边界策略，并补对应测试。当前项目不为尚未发生的故障预先堆叠判断。

## 面试表达

可以这样说明本单元：

> 我先按业务场景列出必须处理的错误，再删除没有验收依据的防御代码。验证码接口保留非法输入、验证码不存在、验证码不匹配和 Redis 不可用；RedisStore 删除了协议错误枚举、响应大小上限和重复格式兜底，只按当前 Redis 命令契约读取结果。这样主流程更容易阅读，同时通过 HTTP 回归确认错误码和一次性消费行为没有变化。

## 本单元结束条件

代码已构建，验证码正常流程、输入错误、重复消费和 Redis 不可用均已实际验证。下一步可以在用户确认本单元的错误边界后，再单独开始 Redis++ 替换；本单元没有提前修改第三方客户端接入。
