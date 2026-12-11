# 阶段 03 教学单元 05：保持最简 Redis 错误边界

日期：2026 年 10 月 21 日

分支：`stage/03-redis-grpc`

本单元根据新版 `AGENTS.md` 简化 Redis++ 异常处理。`RedisStore` 不再区分连接异常、超时异常和命令异常，只在第三方库与项目业务之间保留一个转换边界：Redis++ 抛出 `sw::redis::Error` 时返回 `RedisStoreError::failed`，上层统一返回 HTTP 503 和错误码 `1004`。

本次修改只涉及 `RedisStore.h` 和 `RedisStore.cpp`：

- `RedisStoreError` 从 `none / connection_failed / command_failed` 简化为 `none / failed`。
- `set()` 和 `erase()` 各保留一个 `catch`。
- `get()` 各保留一个 `catch`，同时继续用 `found` 区分“没有验证码”和“Redis 操作失败”。
- `LogicSystem` 不需要修改，因为它本来只判断是否为 `none`。

这里的 `catch` 位于 `RedisStore` 公共接口边界，作用是把 Redis++ 异常转换成项目自己的简单结果；没有在 `LogicSystem`、HTTP 会话和路由层重复捕获，也没有吞掉异常。业务层只需要知道存储成功或失败，底层具体异常文本继续写入服务端日志。

本机重新构建 GateServer，并复用当前验证码链路验证正常生成、TTL、一次性消费和 Redis 不可用。预期行为保持不变：正常请求返回 `error: 0`，Redis 不可用返回 `error: 1004`；本次没有新增错误码，也没有引入重试、包装异常或多层错误体系。

面试时可以这样表达：

> Redis++ 的异常在存储层统一转换为一个失败结果，业务层只处理成功和不可用两条路径。这样错误边界清晰，避免每层重复 catch；如果以后需要区分超时和命令错误，再根据真实需求扩展，而不是现在提前设计复杂错误体系。
