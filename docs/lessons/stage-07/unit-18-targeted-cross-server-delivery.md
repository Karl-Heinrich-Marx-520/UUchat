# 单元 18：按在线位置定向跨服投递

## 本单元要解决的问题

单元 9 让每种 `PendingDelivery` 都能通过 Redis Pub/Sub 到达其他 ChatServer，但所有实例都订阅同一个公共频道。每台服务收到通知后都查本机 `online_sessions_`；只有真正持有收件人连接的服务能写出 TCP 帧，其余服务只做无效解析和分发。随着实例增加，一条通知的 Redis 接收量和服务端处理量会随节点数一起增长。

单元 16、17 已让 StatusServer 查询某用户当前有效的 `{instance_id, session_id}` 位置。本单元把这份目录用于投递选址：来源实例保留现有本地投递，再把通知发送到该用户所在的远端实例集合。一个实例内即使有多条 Session，也只发布一次；远端实例收到后仍调用原有本地投递逻辑，把帧写给该用户在本机的全部连接。

验收条件是私聊 `2023`、好友申请 `2053` 和处理结果 `2073` 都通过相同路径；同用户跨 2 台 ChatServer 的多条连接各收到且只收到一份通知，第三台无关节点不收到投递；StatusServer 不可用时，已经完成的数据库业务和来源节点本地投递仍能继续。

## 先改变路由，再改变 Pub/Sub 目标

此前 `Server::route_delivery()` 先调用 `deliver_message(delivery)`，然后无条件调用 `relay_->publish(delivery)`。这个顺序先保证来源进程中的连接收到通知，再把同一通知广播到公共频道。广播订阅端没有位置判断，所有实例都参与转发尝试。

现在 `route_delivery()` 仍先调用本地 `deliver_message()`，然后把收件人 ID 交给 `session_lease_->find()`。查询提交到 SessionLease 的 worker，在 StatusServer 查询结束后才执行回调。成功结果是可空的 `OnlineSessionLocations`：空 optional 表示目录故障，成功但空 vector 表示当前没有在线 Session。故障时只记录收件人和查询失败，函数返回；离线时没有远端目标，也自然不会发布。

成功查到位置后，回调遍历 Session 位置，把 `instance_id` 放入 `unordered_set`，并过滤本机 UUID。集合完成去重后，对每个远端实例调用 `relay_->publish_to(instance_id, delivery)`。因此远端消息量由“每条通知发给所有节点”变成“每条通知发给收件人实际所在的每个远端节点”。查询回调运行在 SessionLease worker；它不访问 `sessions_` 或 `online_sessions_`，也不直接使用 Redis 网络客户端。

这个查目录步骤是异步的。本地投递先经 `deliver_message()` post 到 Server strand；目录查询稍后回调，再排队远端发布。因此它保证同一业务通知的本地路径不等待目录，却不承诺本地和远端 Session 之间的全局先后顺序。

## 实例频道及消息订阅

`MessageRelay` 以前只订阅 `uuchat:chat:message`。现在 `kChannelPrefix` 保存 `uuchat:chat:instance:`，`instance_channel(instance_id)` 将此前缀与实例 UUID 拼成频道名。构造函数生成本进程 UUID 后，订阅线程调用 `subscribe(instance_channel(instance_id_))`；收到 Redis 的订阅确认后才让构造完成。每个 ChatServer 因而只接收发送给自身的频道。

订阅载荷仍是项目现有的嵌套 `delivery` JSON，字段继续沿用 `recipient_id`、`notification.id` 和 `notification.body`。接收端去掉了旧 `source` 字段检查：目标频道已经在发送端明确选定，回环不会再投到来源实例，也不需要接收端比较消息来源。JSON 解析成功后，接收循环还原 `PendingDelivery` 并调用构造时传入的 `on_message_`；Server 提供的回调调用 `deliver_message()`。因此 Redis 接收线程不接触 Session 表，后续仍由 Server strand 查找本机用户连接，再将帧交给每条 Session 的发送队列。

## 发布队列及线程所有权

原 `publish()` 在调用方线程直接使用 `publisher_` 执行同步 Redis `PUBLISH`。单元 18 的调用方变成 SessionLease worker，而这个 worker 还负责目录查询、续租和注销。若在查到一个或多个远端实例后同步发布，Redis 网络等待会占住目录 worker，延迟同一实例上的其他用户位置操作。

为避免把网络发布放进目录 worker，接口改为 `publish_to(instance_id, delivery)`。它在调用线程把目标频道和完整 JSON 载荷放入 `outbound_`；多个业务来源可能并发提交，因此队列由 `outbound_mutex_` 保护。它不碰 Redis 客户端，也不等待网络。

`consume()` 的订阅循环仍只属于 MessageRelay 自己的线程。每轮 `select()` 前调用 `publish_pending()`：函数先在短临界区内把 `outbound_` swap 到局部队列，然后释放互斥量，再逐条使用 `publisher_` 发布。这样发送网络等待期间不会持有队列锁，新提交者仍可快速入队；发布连接也只有订阅线程使用。Redis 断线重连后，循环再次运行并继续处理后续队列。发布失败仍按原设计记录日志并丢弃该次 Pub/Sub 通知，不把已提交的业务数据库事务改成失败。

线程归属可复述为：

```text
LogicRouter 业务 worker
  -> Server::route_delivery
  -> 本地投递 post 到 Server strand
  -> SessionLease worker 查询 StatusServer
  -> MessageRelay::publish_to 把目标消息加入受锁保护的队列
  -> MessageRelay 订阅线程取队列并使用 publisher_ 发布
  -> 目标实例专属频道
  -> 目标实例订阅线程恢复 PendingDelivery
  -> Server strand 查本地连接
  -> 每条目标 Session 的 strand 和发送队列
```

## 架构变化与限制

本单元没有改变 Token 认证、Session 所有权、Server 的两个在线索引、MySQL 事务或客户端协议。StatusServer 只解析投递位置；Redis Pub/Sub 仍传输通知内容；ChatServer 仍负责业务决策和 TCP 发送。改变的是内部路由：目录位置现在决定 Redis 频道，实例 UUID 集合负责去重。

定向投递减少无关节点处理量，但仍不是可靠投递协议。Pub/Sub 不保存离线通知；目录查询失败时不做广播兜底，来源节点完成的本地投递保留，其他节点不会因本次失败收到实时通知。目录查询与发布之间，连接也可能断开或迁移；消息持久化及客户端历史读取仍是恢复依据。当前 SessionLease 查询仍串行经过每实例的一个 worker。

## 验证结果

2026 年 11 月 27 日，ChatServer 使用 VS 18 2026 x64 的 MSVC Release 目标构建通过。真实 MySQL、Redis、StatusServer、GateServer 和 3 台 ChatServer 验证通过：发送方 2 条 Session、接收方 3 条 Session 分布在 2 台实例，第 3 台实例另有无关账号连接；私聊 `2023`、申请 `2053`、处理结果 `2073` 分别覆盖相关用户的所有连接，每条连接收到一次；申请正文按查看人保留不同用户名。Redis 频道观测确认每条业务通知只向远端目标实例发布，不使用公共广播频道，也不发布给第三台无关实例。StatusServer 中断时，消息仍保存并送达来源实例上的参与者。3 台 ChatServer 正常退出后，测试账号位置均已清理。
