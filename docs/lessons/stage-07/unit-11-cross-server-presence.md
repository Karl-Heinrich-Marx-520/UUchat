# 阶段七单元 11：跨 ChatServer 在线状态查询与订阅

2026 年 11 月 24 日。单元 10 已由用户验收，本单元将位置目录接到客户端在线状态。

## 1. 本单元解决的问题与取舍

单元 10 已能回答“用户 B 在所有 ChatServer 上有哪些有效位置”，但 `Server::watch_peer_status()` 仍从本地 `online_sessions_` 返回 bool，注册与注销路径也只根据本地首条、末条连接推送状态。A 连接服务 1、B 连接服务 2 时，私聊可以互通，A 的标题却显示 B 离线；B 同时连接两台服务时，关闭服务 1 的末条连接还可能错误覆盖服务 2 的在线事实。

本次把客户端可见状态统一为 Redis 查询结果：存在任意有效租约表示在线，成功查询但没有租约表示离线，查询失败表示未知。它是租约时刻的快照，不是消息送达或已读证明。本地 `online_sessions_` 继续承担本机消息投递，不能因目录建立就删除。

初次快照直接查询目录，后续在 Server 内用一个 timer 查询当前被订阅的用户，结果变化才推送。选择轮询是为了同时覆盖正常注销、服务崩溃后租约失效、目录失败与恢复；这些情况不都能靠一次上线或下线广播覆盖。一个 Server 的多个 Session 关注同一用户时，每轮只查询该用户一次。没有增加线程、Redis 连接、MySQL 表、消息广播格式或新客户端帧编号。

代价是状态最终一致：正常网络与少量目标时，变化通常在下一轮查询中出现，等待约 5 秒再加查询耗时；服务崩溃还要等待最后一份 15 秒租约到期，通常约 20 秒内被查询发现。5 秒不是硬实时上限，目录变慢或目标增多都会延长周期。两次查询之间短暂上线又下线的变化可能不被展示。

## 2. 先让接口能够表达未知

`server/ChatServer/include/Server.h` 将 `watch_peer_status()` 的完成参数从 `bool` 改成 `std::optional<bool>`。这里直接使用已有标准类型，不新增状态类：

| C++ 结果 | JSON online | 意义 |
|---|---|---|
| `std::optional<bool>(true)` | `true` | 至少一条有效位置 |
| `std::optional<bool>(false)` | `false` | 成功查询，当前没有位置 |
| `std::nullopt` | `null` | 目录暂不可用 |

`notify_peer_presence()` 同样接受 optional，让初次快照和主动推送表达同一套状态。已有 `OnlineSessionLocations` 则保持原样：有值的空 vector 与 nullopt 本来就代表不同结果。收到位置后用以下语句压缩为客户端所需状态：

```cpp
const auto online = locations
    ? std::optional<bool>(!locations->empty())
    : std::nullopt;
```

注意 optional 的条件判断是“是否有值”，不是内部 bool。一个包含 false 的 optional 仍有值，序列化必须输出 false，不能输出 null。

`MessageProtocol.h` 为已有的在线控制帧补充这一约定注释。请求 `2131 {"peer_id": B}` 不变，`peer_id=0` 仍取消订阅并返回 false；成功快照 `2132` 和主动通知 `2133` 的 online 扩展为可空字段。目录不可用是本次成功返回的“未知状态”，而非伪造离线。请求自身的认证与输入错误仍沿用 `2099`。

## 3. 为订阅观察建立最少状态，再接入生命周期

原有两张订阅索引保留：`presence_subscribers_` 按目标用户查本地 Session，`subscribed_peer_by_session_` 反向定位每条连接唯一关注的对象。新增成员紧接着这些职责：

```cpp
boost::asio::steady_timer presence_timer_;
std::unordered_map<std::int64_t, std::optional<bool>> peer_presence_;
std::size_t pending_presence_queries_ = 0;
```

`presence_timer_` 在监听器之后声明，构造函数按成员顺序执行 `presence_timer_(strand_)`，其回调天然位于 Server strand。头文件补充 steady_timer 和 cstddef，实现在 chrono 中指定 5 秒；这些都是本次直接使用的依赖。

`peer_presence_` 每个被订阅用户只有一个最近结果，它同时提供每轮需要查询的唯一用户集合。它没有保存用户全部 Session，也不承担在线目录职责，只用于判断是否需要推送变化。一个用户没有本地订阅者后就删除此项。

`pending_presence_queries_` 只记录本轮尚未返回的目录查询数。它用于决定什么时候挂下一轮 timer，不参与账号在线判断。三者和订阅索引都只在 Server strand 修改；Redis 操作仍归 `OnlineSessionRegistry` 的单个 worker，Session 发送仍归每条连接的 strand。

`Server::start()` 原先只登记 accept，现在随后调用 `wait_for_presence_poll()`。`Server::stop()` 在关闭 acceptor 后取消 presence timer，再沿用已有 Session 停止流程。取消回调不会挂下一轮；在途查询也会依据 acceptor 已关闭而结束，因此网络 io_context 能自然收尾。

## 4. 删除本地首连接、末连接直接推状态的旧路径

`Server::register_online_session()` 继续等待 Redis 登记，检查连接仍存在，再将用户到 UUID 的映射加入本地 `online_sessions_`，最后通知 Session 可以回复认证成功。删除的是 `was_offline` 及其 `notify_peer_presence(user_id, true)`，因为“本地原来没有连接”不能说明整个系统原来离线。

`Server::remove_session()` 继续清理订阅、提交 Redis 精确注销、按 UUID 删除本地账号索引、释放 sessions_ 所有权。删除的是“本地剩余为 0 就推 false”的条件。`removed` 临时变量只为这个条件服务，也随之删除，局部直接用 `registered != last` 完成本地删除。剩余计数仍用于原有日志。

这样，连接生命周期负责更新目录，状态观察负责读取目录；不会同时存在两种来源互相覆盖。无论变化来自本机、另一服务、崩溃后的过期，订阅者都按查询结果更新。消息转发的本地索引与 `route_delivery()` 保持原有职责。

## 5. 初次订阅如何跨 worker 取得快照

`watch_peer_status()` 先把调用投到 Server strand。原来的“同步读本地表”替换成一次异步目录往返，因此执行顺序也需要调整。

第一步调用 `remove_presence_subscription(session_id)`，移除旧目标，避免切换期间继续把它当作当前订阅。若 peer_id 为 0、Session 已从所有权表移除，或 Server 已停止，就完成回调而不查询 Redis。取消仍返回 false；连接已经停止时，Session 回程检查会丢弃响应。

第二步调用单元 10 已有的 `find_online_sessions(peer_id, callback)`。它把参数交给登记 worker，worker 用 Redis TIME 与 Lua 清除过期位置并读取结果，再把结果 post 回 Server strand。该入口已有底层 I/O executor 的 work guard，因此正常停服不会在结果回到网络线程前结束。

第三步回到 Server strand，再检查等待期间是否注销或停服。连接已经消失就回 nullopt，不重新建立订阅；否则将位置结果转换成 optional<bool>。

第四步先对已经关注该用户的其他连接调用 `notify_peer_presence()`，让它们知道这次查询发现的变化。随后将新 Session 加入两张订阅索引，写入 `peer_presence_[peer_id]`，最后 `on_watched(online)` 返回自己的快照。先通知旧订阅者、后添加新订阅者，使新订阅者首先收到自己的 `2132`，无需先处理一条 `2133` 才知道查询结果。

这个过程不是单元 4 的“本地表读取与登记在同一瞬间完成”。它读取的是目录时刻的快照，后续变化由轮询发现。快照查询和轮询查询都经同一个登记 worker 串行处理，并按结果提交顺序回到同一个 Server strand，所以这里不用再加结果版本号或额外锁。

## 6. 最近结果怎样比较，以及为何能安全移除订阅

`remove_presence_subscription()` 原先已经能通过反向索引定位旧目标，在目标范围内找到唯一 Session UUID 并精确移除。本次只增加一步：该用户已经没有订阅者时，删除 `peer_presence_` 对应项，然后删除反向索引。Session 关闭和切换目标共用此路径，不留下只用于轮询的空订阅状态。

`notify_peer_presence(peer_id, online)` 先取得当前订阅范围，无订阅者立即返回。存在订阅者时，`peer_presence_.at(peer_id)` 必定存在，因为建立订阅时已在同一 Server strand 写入最近状态。比较逻辑为：

```cpp
auto& previous = peer_presence_.at(peer_id);
if (previous == online) return;
previous = online;
```

optional 比较同时覆盖在线、离线、未知。连续成功查询仍在线不重复通知；连续查询失败也只在首次进入未知时通知。目录恢复后，即使恢复为故障前相同的 bool，也与 nullopt 不同，因此会再次推送并解除客户端未知展示。

发现变化后构造现有 `2133` 帧，正文包含目标 peer_id 和 true、false 或 null，再逐条调用 Session::deliver()。数据继续经 Session strand、发送队列、async_write 写出，Server 不直接访问 socket。推送给本服务的所有订阅者，不向没有关注该用户的账号广播。

轮询发出后，订阅者可能关闭或改目标。查询回程不持有旧 Session 清单，只查询此刻的订阅索引，因此没有订阅者时被丢弃；新连接建立订阅时又会获得自己的目录快照。

## 7. 一个 timer 如何覆盖全部用户并避免轮次堆积

`wait_for_presence_poll()` 先执行 `expires_after(5s)`，再登记一个回调。回调看到取消或监听器已关闭就结束，真实 timer 错误仍交给已有程序终止边界；正常到期时按以下顺序运行：

1. 用 `peer_presence_.size()` 设置本轮查询数。没有订阅目标就直接挂下一次等待，不访问 Redis。
2. 遍历最近结果表的用户键，每个用户调用一次 `find_online_sessions()`。多个 Session 关注同一用户仍只有一项，因此不会重复查询。
3. 每个结果回到 Server strand，服务仍运行时调用 `notify_peer_presence()`，随后递减尚未返回数。
4. 只有计数归零且服务仍运行，才再次调用 `wait_for_presence_poll()`，从本轮结束开始等待 5 秒。

提交查询是异步的，在循环结束前不会内联修改被遍历的 map；所有订阅修改与结果处理又由 Server strand 串行执行。轮询不用独立线程，也不用定时开启新的线程池。计数只描述已提交的本轮任务，期间新增或取消订阅不会改变它，新增目标自然进入下一轮。

相比固定每 5 秒无条件提交一批任务，这种方式不会在 Redis 持续变慢时积压多轮轮询。它仍逐用户查询，和登记、续租共用登记 worker；目标很多时可能挤占租约维护时间，本单元没有承诺大规模容量，也没有新增批量命令或优先级队列。

## 8. Session 如何传回三种状态

`Session::handle_query_online()` 保留原有认证和输入校验、一次业务在途、peer_id=0 取消等行为；只把 Server 回调参数改成 optional<bool>，然后仍 post 回 Session strand。

回程清除 processing_，Session 已停止就不发送；正常时组装 `2132`：

```cpp
{"online", online ? nlohmann::json(*online) : nlohmann::json(nullptr)}
```

JSON 库不会在这里自动转换 optional，而是明确选择 bool 或 null。随后调用原 send() 排队，再 dispatch_next() 推进下一条业务。目录查询等待时，普通请求留在 Session 请求队列，读取与独立心跳处理继续沿用原有路径。

没有给未知创建一个新的错误码：有效请求可以正常完成，只是目前无法确定对方状态。Redis 失败不会清除连接身份，不影响本 Session 其他正常功能是否可继续运行。

## 9. Qt 只接入可空字段，复用既有展示

`client/UUchat/chatconnection.cpp` 对 `2132` 的检查从只接受 bool 改成接受 bool 或 null，peer_id 仍须匹配唯一在途查询。bool 沿用 `finish_peer_status()` 的成功信号；null 通过同一个函数传入说明字符串，释放本次在途状态，再发已有 `peer_status_failed` 信号。排队的最新查询意图仍会继续提交。

`2133` 同样接受 bool 或 null。bool 发 `peer_status_received`，null 发 `peer_status_failed`，但主动通知不会调用 finish_peer_status()，不会结束另一条查询。头文件补充注释，说明两种信号同时服务快照与推送。

`ChatPage` 已在 peer_status_failed 中显示灰色“在线状态未知 · 可刷新”，因此没有新建控件或页面。恢复通知沿用绿色在线、灰色离线展示；已有检查只更新当前选中的 peer_id，保留旧目标隔离。成功状态的提示文字改成跨服务状态及约 5 秒重查，避免继续称为“当前 ChatServer 状态”。未知提示说明服务端会自动重查，用户仍可手工刷新。

草稿、消息、未读和本地缓存均不由状态信号修改。Qt 与 ChatServer 必须配套更新，旧 Qt 不能正确识别新增的 null 状态。客户端 README 与文档索引更新为当前行为，阶段出口与用户学习笔记保留原有历史。

## 10. 把完整运行流程串起来

```text
A 打开 B 私聊
  → Session A 验证 2131，保持请求在途
  → Server strand 移除旧订阅
  → 登记 worker 查询 B 在全部服务的有效位置
  → Server strand 建立 B 的订阅并记录最近状态
  → Session A strand 返回 2132
  → Qt 显示在线 / 离线 / 未知

约 5 秒后开始一轮查询
  → 每个被订阅用户查询一次
  → 登记 worker 读取 Redis 并清理过期租约
  → Server strand 与最近结果比较
  → 有变化才向当前订阅者发送 2133
  → Qt 更新标题，保留草稿
```

B 正常关闭时，所属 Server 提交精确注销，下一轮看不到最后一条位置才显示离线。B 所在进程崩溃时没有 stop()，位置先等待 15 秒租约失效，再由查询清理；如果 B 在另一服务仍有有效位置，状态保持在线。目录失败返回 null，恢复后的查询再次更新，全部使用同一条观察链路。

## 11. 本次实际验证与边界

MSVC Release ChatServer、正式 Qt 客户端及使用当前 Qt 源码的观察程序构建通过。真实两个 ChatServer 验证了跨服务初次快照、两个订阅者共享用户状态、本地末连接关闭但远端仍在线、全部连接关闭后离线通知、重新上线、重复查询不重复推送、切换与取消订阅。受控 Redis 错误键验证了初次未知及自动恢复。

真实 Qt 连接服务 1，目标用户连接服务 2，标题正确显示在线；强杀测试服务 2 后，在租约到期与后续轮询后无需刷新自动显示离线。查询故障时自动显示未知，恢复后重新显示离线，认证连接和草稿保持。在线与未知截图已检查。正常停服回收 timer 与在途任务并退出，临时账号、键和测试进程清理，原服务状态恢复。没有重跑旧单元的全部消息或数据库故障验证。

目录是周期采样，客户端展示的是最近一次查询结果，不能即时证明远端 socket 可用；Redis 长时间不可用或维护任务排队也可能让仍在连接的用户暂时失去租约。用户标识对应零个有效位置时返回离线，不额外查询 MySQL 判断账号是否存在。当前只观察本服务客户端实际订阅的用户，没有全量好友在线列表、在线时长记录或连接数压测。
