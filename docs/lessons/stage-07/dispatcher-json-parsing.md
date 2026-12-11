# MessageDispatcher：集中解析 JSON

这次整理针对 `MessageDispatcher.cpp` 中重复出现的 JSON 解析代码。此前认证、回显、消息、好友和搜索等 11 个处理函数都各自解析 `request.body`，并把解析异常转换为同一个 `invalid_json` 响应；新增业务时容易再次复制这段代码，阅读时也需要先越过重复逻辑才能看到业务字段。

## 从分发入口开始阅读

`Session` 收到完整 ILV 帧后，将普通业务交给 `LogicContext` 的 strand，再调用 `MessageDispatcher::dispatch()`。本次没有改变对象所有权和线程边界：Dispatcher 仍借用所属 Context 的存储，处理函数同步执行，JSON 对象仅在此次 `dispatch()` 调用中存活。

在 `dispatch()` 开头，认证请求先检查连接是否已经绑定身份；其他请求先检查是否已经认证。这样，即使请求正文不是合法 JSON，已认证连接再次认证仍返回 `already_authenticated`，未认证连接访问普通业务仍返回 `authentication_required`，与原来一致。

接下来第一个 `switch` 检查消息编号是否受 Dispatcher 支持。未知编号直接返回 `unknown_message`，不会因为正文不是 JSON 而改变错误类型。认证通过且编号受支持后，入口才执行：

```cpp
const auto input = nlohmann::json::parse(request.body, nullptr, false);
if (input.is_discarded()) {
    return {error_response(request.id, ErrorCode::invalid_json, "invalid json"), std::nullopt};
}
```

这里的 `false` 表示语法错误时返回特殊的 discarded 值，由入口统一转换为 `invalid_json`；合法 JSON 值包括对象、数组和 `null`，是否满足具体协议仍由处理函数判断。解析只针对 Dispatcher 管辖的请求；Session 直接处理的心跳和在线状态订阅保留原路径。

## 处理函数怎样使用结果

第二个 `switch` 按原消息编号调用处理函数，新增 `const nlohmann::json& input` 参数。引用指向 `dispatch()` 的局部对象，处理函数在本次调用内同步使用，不保存引用或跨异步任务传递。原 `request` 仍提供消息编号等信息，身份仍从 Session 传入，不从客户端正文读取。

认证、回显、发送消息、收件查询、历史查询、好友申请、申请处理、好友申请列表、好友列表、用户搜索和最近会话这 11 个处理函数都删除各自的解析及异常转换，改为从 `input` 检查字段，再执行原有业务。例如 `handle_send_message()` 仍校验接收人、正文和请求 ID，之后才保存消息并生成投递动作；分页处理仍限制游标范围和每页条数。错误码、字段约束、数据库操作和在线投递未变。

两个 `switch` 分别决定“是否支持该编号”和“调用哪个处理函数”，因此新增编号时需要同时更新两处；这是保持未知消息错误优先级的当前取舍，后续若重复维护造成实际负担再考虑合并，不引入额外的通用路由框架。

MSVC Release ChatServer 构建通过。真实服务验证了未认证和重复认证的错误优先级、未知编号、各处理函数的非法 JSON 与缺字段，以及正常回显、消息发送和读取；心跳、在线状态和 Qt 代码没有改动。
