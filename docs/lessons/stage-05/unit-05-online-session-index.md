# 阶段五单元 5：按用户查找在线 Session

日期：2026 年 11 月 7 日。

本单元为 ChatServer 增加已认证用户到连接的索引。此前每个 Session 知道自己的 `user_id_`，Server 只按 UUID 管理连接；认证之后，服务器仍不能通过目标用户 ID 找到对应连接。现在 Server 记录用户当前有哪些已认证 Session，并在连接关闭时精确移除记录，为后续消息转发准备查找入口。

本单元不转发消息，不增加协议消息类型，也不改 Qt 界面。相同用户可以同时拥有多条 Session；索引不暗中施加单点登录规则。

## 1. 两张表分别表达什么

查看 `server/ChatServer/include/Server.h`。原有的 `sessions_` 仍然是连接所有权表：

```cpp
std::unordered_map<std::string, std::shared_ptr<Session>> sessions_;
```

键是 UUID Session ID，值是 `shared_ptr<Session>`。Server 通过这张表保持活动连接对象存活。

新增的 `online_sessions_` 是按用户查询的索引：

```cpp
std::unordered_multimap<std::int64_t, std::string> online_sessions_;
```

键是认证得到的用户 ID，值是 Session UUID。使用 `unordered_multimap` 是因为一个用户可以有多个连接；索引只保存 UUID，不再持有一份 `shared_ptr`，所以 Session 的所有权仍由 `sessions_` 单独表达。两张表都只允许在 Server strand 中访问和修改。

可以把一个已认证用户的状态读成：

```text
sessions_:
  session-uuid-A -> shared_ptr<Session A>
  session-uuid-B -> shared_ptr<Session B>

online_sessions_:
  user-10001 -> session-uuid-A
  user-10001 -> session-uuid-B
```

UUID 继续回答“是哪条连接”，用户 ID 回答“这条连接认证成谁”。索引把两种身份关联起来，但没有把它们合并。

## 2. 认证结果怎样进入索引

沿 `server/ChatServer/src/Session.cpp::dispatch_next()` 阅读认证成功路径。逻辑线程返回 `authenticated_user_id` 后，结果先回到 Session strand。这里将 ID 写入 `user_id_`，再把 `2012` 认证响应放进该 Session 的发送队列，然后调用：

```cpp
server.register_online_session(user_id, session_id, [self] {
    boost::asio::post(self->strand_, [self] {
        self->processing_ = false;
        if (!self->stopped_) {
            self->dispatch_next();
        }
    });
});
```

`register_online_session()` 在 `server/ChatServer/src/Server.cpp` 中把登记任务投到 Server strand。插入完成后，完成回调仍处在 Server strand；回调不直接改 Session 状态，而是再投回该 Session 自己的 strand。那里才把 `processing_` 清为 `false` 并继续请求队列。

这次跨 executor 往返有一个实际作用：假设客户端把认证帧和下一条普通请求连续发送，后一个请求会先排在 Session 的 `request_queue_` 中。`processing_` 在 Server 确认用户索引登记前一直保持为 `true`，所以普通请求不会抢先进入业务线程。索引准备好后，Session strand 才继续出队。这样后续消息路由不会遇到“Session 已经认证，但按用户查找还找不到它”的竞态窗口。

这里仍然由 Session strand 写 `user_id_`、`processing_` 和请求队列；由 Server strand 写两张 Server 表。完成回调负责在两个执行器之间衔接顺序，没有引入 mutex，也没有让业务线程直接读写任何一方的状态。

## 3. 断开时怎样只移除对应连接

`Session::stop()` 已在本 Session strand 中幂等关闭连接。现在它调用 `Server::remove_session()` 时同时传入不可变的 Session UUID 和当前可选 `user_id_`：

```cpp
server_.remove_session(self->id_, self->user_id_);
```

未认证连接的 `user_id_` 为空，只需要从 `sessions_` 移除。已认证连接还要从 `online_sessions_` 的同用户范围中找到 UUID 完全相同的那条记录并删除，然后再从 `sessions_` 删除所有权记录。

删除时不能只按用户 ID 清理。若 Alice 同时有 Session A 和 Session B，关闭 A 只能移除 `10001 -> A`；`10001 -> B` 必须保留。`equal_range(user_id)` 先限定查询范围，随后按 Session UUID 匹配，正是为了表达这个生命周期边界。

Session 的析构时间仍由异步回调持有的 `shared_ptr` 决定。在线索引只记录其 UUID，不会改变既有异步保活关系；注销索引也不代表 Session 一定已经析构。

## 4. 运行结果和本单元边界

本机以 MSVC Visual Studio x64 构建 ChatServer 成功。运行验证中，用户 `10001` 建立两条认证连接，用户 `10002` 建立一条；认证与回显请求连续发送时顺序正确。关闭 `10001` 的其中一条连接后，该用户在线连接数由 2 降为 1，剩余连接和 `10002` 的连接仍可正常回显；全部关闭后两名用户的在线连接数都归零，ChatServer 正常退出。验证后移除了临时 Redis epoch 和 Token 键。

当前索引尚未被业务消息查询，也没有用户到用户的消息转发。后续单元会使用该索引查找接收方，再由目标 Session 自己的 strand 排队发送；是否限制同一用户重复登录仍不属于本单元。
