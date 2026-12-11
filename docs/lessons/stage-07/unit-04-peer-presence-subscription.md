# 阶段七单元 4：订阅私聊对象的在线变化

**单元 4 的核心，是把“查询一次在线状态”扩展为“先取得当前状态，再持续接收这个对象的状态变化”。** 原有的 Session、请求队列和发送队列继续承担各自职责；新增的订阅关系由 Server 管理，在线变化也直接从 Server 的连接登记与注销路径产生。

下面以提交 `6dade1e` 的完整差异为依据，按代码修改之间的依赖顺序讲解。先把协议和订阅数据结构准备好，再建立订阅与清理路径，随后接入状态变化，最后说明 Session 和 Qt 怎样配合。这里的顺序是理解这次修改的顺序；运行时，入口仍然是客户端发来 `2131`。本单元的前置版本为 `b28e39a`。

## 1. 先明确原实现缺少什么，再决定新增状态放在哪里

单元 3 的运行过程是：A 打开 B 的聊天框，发送 `2131`；服务端读取 `online_sessions_`，通过 `2132` 返回 B 此刻是否在线。这条请求结束后，Server 没有保存“A 这条连接正在查看 B”这件事，所以 B 随后登录或退出，Server 都不知道应该更新谁的界面。

本单元需要补上这段关系：**哪条 Session，正在关注哪个用户。** 当前界面一次选中一个私聊对象，因此每条连接只需要一个订阅。假设同一个账号 A 有 A1、A2 两条连接，A1 可以查看 B，A2 可以查看 C；两条连接的订阅互不影响。

订阅放在 Server 中，是因为它已经拥有在线索引，也负责认证连接的登记与注销。这样，读取在线状态、修改订阅和产生状态变化，都可以在原有 Server strand 中串行执行。Session 继续负责自身身份、请求顺序与网络发送，不再保存另一份订阅目标；这避免了两个对象维护同一关系。

## 2. 先扩展协议，区分“请求完成”与“主动通知”

改动位置是 [MessageProtocol.h:24](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/MessageProtocol.h:24)，新增：

```cpp
inline constexpr MessageId kPeerPresenceChanged = 2133;
```

原有 `2131/2132` 保留，但含义扩大了：

| 消息 | 示例 | 现在的作用 |
|---|---|---|
| `2131` | `{"peer_id":10002}` | 替换本连接的订阅，并查询 10002 的当前状态 |
| `2131` | `{"peer_id":0}` | 取消本连接的订阅 |
| `2132` | `{"error":0,"msg":"ok","peer_id":10002,"online":true}` | 请求完成，返回在线快照 |
| `2132` | `{"error":0,"msg":"ok","peer_id":0,"online":false}` | 取消完成 |
| `2133` | `{"peer_id":10002,"online":false}` | 服务端主动通知：目标变为离线 |

为什么需要单独的 `2133`？因为客户端可能正在等待 C 的查询结果，同时收到此前订阅的 B 的状态通知。如果两种消息共用一个编号，客户端容易把通知误认为查询完成，从而清掉错误的在途状态。

`2132` 回答“这条请求处理完了吗”，`2133` 表达“已经订阅的对象发生变化”。两者可以更新同一个状态标签，但对协议状态机的作用不同。取消响应中的 `online=false` 只是协议约定，并不表示某个真实用户离线。

## 3. 为了找到订阅者，并能精确取消订阅，增加两个方向的索引

改动位置是 [Server.h:65](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/Server.h:65)。原有两张表继续保留，新增两张订阅表：

```cpp
// 原有：连接所有权和用户在线连接索引。
std::unordered_map<std::string, std::shared_ptr<Session>> sessions_;
std::unordered_multimap<std::int64_t, std::string> online_sessions_;

// 新增：目标用户 → 订阅者 UUID。
std::unordered_multimap<std::int64_t, std::string> presence_subscribers_;

// 新增：订阅者 UUID → 唯一目标用户。
std::unordered_map<std::string, std::int64_t> subscribed_peer_by_session_;
```

这几张表的用途可以用一个例子分清楚。假设 B 有两条在线连接 B1、B2，A1、A2 都正在查看 B：

```text
online_sessions_：
    B → B1
    B → B2

presence_subscribers_：
    B → A1
    B → A2

subscribed_peer_by_session_：
    A1 → B
    A2 → B
```

`online_sessions_` 回答“B 自己有哪些在线连接”；`presence_subscribers_` 回答“B 的状态变化应该通知哪些连接”。虽然二者类型相同，业务含义完全不同。

正向订阅表使用 `unordered_multimap`，因为多个连接可以关注同一个用户。反向表使用 `unordered_map`，因为一条连接最多关注一个目标。反向表可以省去取消订阅时对全体订阅记录的扫描：先通过 UUID 找到旧目标，再去那个目标的订阅者范围内删除。

两张订阅表只保存 UUID，不保存 `shared_ptr<Session>`，因此不会额外延长连接生命周期。需要投递时，再通过 `sessions_` 取得对象。它们都是 Server 的成员，默认构造为空，所以构造函数不需要新增参数或初始化逻辑。所有访问继续归 Server strand 管理。

## 4. 先写精确删除函数，为替换、取消和断线提供共同基础

新增函数是 [Server.cpp:116](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:116) 的 `remove_presence_subscription()`，其私有声明也加入了 `Server.h`。

```cpp
const auto subscription = subscribed_peer_by_session_.find(session_id);
if (subscription == subscribed_peer_by_session_.end()) {
    return;
}

const auto [first, last] =
    presence_subscribers_.equal_range(subscription->second);

const auto watcher = std::find_if(first, last,
    [&session_id](const auto& entry) {
        return entry.second == session_id;
    });

if (watcher != last) {
    presence_subscribers_.erase(watcher);
}
subscribed_peer_by_session_.erase(subscription);
```

顺着 A1 取消对 B 的关注来读：先在反向表里查 A1，得到它原来关注 B；随后 `equal_range(B)` 取得所有关注 B 的记录，再在其中找到值为 A1 的那一项；删除 `(B,A1)` 后，再删除反向表里的 `(A1,B)`。此时 A2 的订阅仍然保留。

这里不能直接执行 `presence_subscribers_.erase(B)`，因为按键删除会把所有关注 B 的连接一起移除。

如果 A1 原本没有订阅，函数直接返回。这让首次订阅、重复取消和未订阅连接断开都能共用此函数。它没有自行 `post()`：调用者必须已经位于 Server strand 内，这样调用后清理立即完成，后续操作可以直接建立在清理结果上。

## 5. 有了删除路径，再把“普通查询”改为“替换订阅并返回快照”

原来的 `query_online(user_id, callback)` 被替换为 [Server.cpp:101](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:101) 的：

```cpp
void Server::watch_peer_status(
    std::string session_id,
    std::int64_t peer_id,
    std::function<void(bool)> on_watched)
```

新增 `session_id` 参数，是为了标识订阅者；`peer_id` 仍然表示被关注的用户。例如 A1 查看 B，传入的是 `session_id=A1`、`peer_id=B`，两个 ID 分属不同层次。

函数先把任务提交到 Server strand，再执行下面这段核心代码：

```cpp
remove_presence_subscription(session_id);

if (peer_id > 0 && sessions_.contains(session_id)) {
    presence_subscribers_.emplace(peer_id, session_id);
    subscribed_peer_by_session_.emplace(session_id, peer_id);
}

on_watched(peer_id > 0 && online_sessions_.contains(peer_id));
```

第一步删除旧订阅。因此 A1 从 B 切换到 C 时，旧关系先消失，再建立新关系；重复关注 B 也不会累积多条相同订阅。

第二步登记新关系。`peer_id > 0` 表示确实有目标，传入 0 时自然只删除、不新增。`sessions_.contains(session_id)` 检查连接是否仍登记在 Server 中：如果注销已经先执行，迟到的订阅任务不能重新留下失效 UUID。

第三步读取在线索引，并调用完成回调。这里没有访问数据库；正 ID 的结果取决于 `online_sessions_`，取消操作统一得到 false。函数中的 `post()` 只是提交任务，因此调用 `watch_peer_status()` 返回时，这些操作未必已经执行；完成通知来自 `on_watched()`。

**这段修改最重要的设计，是订阅与快照处在同一个 Server strand 任务里。** 如果把两步拆开，可能出现：先查询到 B 离线，随后 B 上线，此时 A1 尚未订阅，最后才登记订阅。这样 A1 拿到旧快照，又错过上线通知，界面就一直停在离线。

当前实现中，B 的上线登记只能排在整个任务之前或之后：排在之前，快照直接返回在线；排在之后，订阅已经存在，随后会收到上线通知。这里保证的是 Server strand 中这些操作之间不会交错，无需增加一把保护订阅表的锁。

## 6. 订阅关系建立后，先补上通知出口，再接入上线与离线来源

通知出口是 [Server.cpp:132](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:132) 的 `notify_peer_presence()`。为构造通知正文，`Server.cpp` 同时增加了 `nlohmann/json.hpp`。

```cpp
const auto [first, last] = presence_subscribers_.equal_range(peer_id);
if (first == last) {
    return;
}

const protocol::Frame notification{
    protocol::kPeerPresenceChanged,
    nlohmann::json{{"peer_id", peer_id}, {"online", online}}.dump(),
};

for (auto entry = first; entry != last; ++entry) {
    sessions_.at(entry->second)->deliver(notification);
}
```

执行时，先找到关注目标用户的全部 UUID。没有订阅者就结束；有订阅者才构造 `2133` 帧，JSON 只序列化一次，然后分别交给各连接的 `deliver()`。`deliver()` 按值接收帧，因此每个接收连接拥有自己的通知副本，可以独立进入发送流程。

这里使用 `sessions_.at(UUID)`，依赖的是一个明确约束：两张订阅表和连接表都归 Server strand 管理，而且注销时先删除订阅，再删除连接所有权记录。因此有效订阅中的 UUID 应当能在连接表中找到。

注意 Server 此时没有直接操作任何目标 socket。`deliver()` 是原有的跨 strand 入口，后面仍会进入接收者自己的 strand 和发送队列。

接下来，才能把这个出口接到两个真实的状态变化来源。

## 7. 上线路径判断“原来有没有连接”，离线路径判断“现在还有没有连接”

先看 [Server.cpp:45](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:45) 的 `register_online_session()`，核心变化是：

```cpp
const bool was_offline = !online_sessions_.contains(user_id);
online_sessions_.emplace(user_id, session_id);

if (was_offline) {
    notify_peer_presence(user_id, true);
}
on_registered();
```

`was_offline` 必须在插入前计算，否则插入后 `contains(user_id)` 一定为真，就无法判断这是首条连接。

假设 B1 首次认证，插入前 B 的连接数是 0，插入后变为 1，因此通知在线。随后 B2 认证，连接数从 1 变为 2，账号仍然在线，不再通知。`on_registered()` 继续原有认证完成流程，所以在线状态的登记点仍是认证成功之后；刚建立 TCP 连接还不能算用户在线。

再看 [Server.cpp:63](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Server.cpp:63) 的 `remove_session()`。注销任务先执行：

```cpp
remove_presence_subscription(session_id);
```

这一步删除的是“本连接关注别人”的关系。例如 A1 关闭，先清理 A1 对 B 的关注，之后 B 再变化就不会把通知投给已经注销的 A1。

然后在 `online_sessions_` 中，通过用户 ID 取得范围，再精确找到当前 UUID。删除部分新增了实际删除标志与剩余数量判断：

```cpp
const bool removed = registered != last;
if (removed) {
    online_sessions_.erase(registered);
}

const auto remaining = online_sessions_.count(*user_id);
if (removed && remaining == 0) {
    notify_peer_presence(*user_id, false);
}
```

`removed` 在删除前保存，因为删除后不能继续拿已经失效的 `registered` 迭代器判断。只有确实删除了一条在线连接，而且该用户已经没有其他连接，才通知离线。最后才执行原有的 `sessions_.erase(session_id)`。

这几种情况就清楚了：

| 连接变化 | 账号状态 | 是否通知 |
|---|---|---|
| B 的连接数 `0→1` | 离线变在线 | `2133 true` |
| `1→2` | 仍在线 | 不通知 |
| `2→1` | 仍在线 | 不通知 |
| `1→0` | 在线变离线 | `2133 false` |
| 没有实际删掉在线项 | 没有新的状态转换 | 不通知 |

本单元没有给正常断开、空闲超时和停服分别写一套清理。它们原本都会进入 [Session::stop():61](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Session.cpp:61)，再调用 `server_.remove_session(id_, user_id_)`，所以修改这一条共同出口，就覆盖了这些路径。

## 8. 接着修改 Session 的调用点，让请求顺序、回调和生命周期继续成立

入口仍然是 [Session::dispatch_next():241](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Session.cpp:241)。原有代码取出队首请求、置 `processing_=true`，遇到 `2131` 时调用 `handle_query_online()`。这条路径不经过 LogicRouter，因为操作的是 Server 的内存索引。

本单元在 [Session.cpp:117](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Session.cpp:117) 主要改了两处。首先，输入检查从拒绝 `peer_id <= 0` 改为拒绝 `peer_id < 0`，允许 0 表示取消，错误提示也同步说明此约定。认证、JSON、整数类型及 int64 上界检查继续保留。非法输入在进入 Server 前就返回错误，因此不会删除当前已有订阅。

其次，把原查询调用换成：

```cpp
server_.watch_peer_status(id_, peer_id,
    [self = shared_from_this(), executor, peer_id,
     work = boost::asio::make_work_guard(
         executor.get_inner_executor())](bool online) mutable {
        boost::asio::post(executor,
            [self = std::move(self), peer_id, online,
             work = std::move(work)] {
                self->processing_ = false;
                if (self->stopped_) return;
                self->send(protocol::kQueryOnlineResponse, nlohmann::json{
                    {"error", 0}, {"msg", "ok"},
                    {"peer_id", peer_id}, {"online", online},
                }.dump());
                self->dispatch_next();
            });
    });
```

这段回调的大部分结构来自单元 3，本单元保留它，是因为请求仍然需要完成同样的异步往返。沿执行位置来看：

1. 在本 Session strand 中，复制 `strand_` 得到 `executor`，把自己的 UUID 和目标 ID 交给 Server。
2. Server strand 修改订阅、读取快照，再调用外层回调。外层只拿到 `online`，立即把结果投回原 Session strand。
3. 回到 Session strand，清除 `processing_`；如果连接已停止就结束，否则发送 `2132`，再处理下一条排队请求。

`self` 保持 Session 对象在回调期间存活；`work` 保持底层 I/O 执行器的工作计数，覆盖这次异步往返；`executor` 决定结果在哪里应用。三者作用不同，复制 strand 也不会创建一条新的串行通道。

这里尤其要分清：**对象仍然存活，不代表连接仍然有效。** 因此回到自身 strand 后仍要检查 `stopped_`。反过来，Server 也不会在自己的 strand 中直接修改 Session 的 `processing_` 或发送队列。

`Session.h` 对这个函数的注释同步改为“替换订阅、回传快照并推进下一条”，声明和实际行为保持一致。

## 9. 再看快照与变化通知为什么能按正确顺序发出去

假设 A1 刚订阅 B，得到离线快照，紧接着 B 上线。现在存在两条返回路径：快照回调投递到 A1 strand；上线通知通过原有 [Session::deliver():161](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Session.cpp:161) 投递到同一个 A1 strand。

```cpp
boost::asio::post(strand_,
    [self = shared_from_this(), notification = std::move(notification)] {
        if (self->stopped_) {
            return;
        }
        self->send(notification.id, notification.body);
    });
```

顺序来自具体的提交关系：订阅任务仍在 Server strand 中执行时，就已经通过 `on_watched()` 向 A1 strand 提交快照处理；只有该 Server 任务结束，后续上线任务才能执行并提交变化通知。因此这里先提交 `2132` 的处理，再提交 `2133` 的处理。

两者回到 A1 strand 后，都会进入原有 `send()`：编码帧，放进发送队列，再由 `writing_` 与 `write_next()` 控制逐帧写出。于是快照先入队，后续变化再入队，不会出现“先显示新的在线，随后又被旧的离线快照覆盖”的反转。

这里不能只用“strand 会串行”解释全部顺序。串行解决的是不同时执行；本实现还通过同一 Server strand 中明确先后发生的两次投递，建立了快照与变化之间的顺序，最后由 Session 的发送队列延续这一顺序。

## 10. 服务端路径完整后，Qt 才接入新语义，并区分响应和推送

客户端对应新增 `2133` 常量，主要改动在 [chatconnection.cpp:125](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.cpp:125)。`query_peer_status()` 同样允许 0，但取消仍然经过原有的单在途请求流程：

```cpp
if (!is_authenticated() || peer_id < 0) return;
if (pending_status_peer_) {
    queued_status_peer_ = peer_id;
    return;
}
pending_status_peer_ = peer_id;
send_frame(kQueryOnlineRequest, QJsonObject{{"peer_id", peer_id}});
```

`pending_status_peer_` 表示正在等待的请求，`queued_status_peer_` 只保留用户最新意图。比如 B 的查询还没返回，用户切到 C，随后取消选择，排队目标先是 C，随后被 0 覆盖。等 B 的响应到达，原有 `finish_peer_status()` 结束当前请求，再提交最新的取消操作，最后服务端就不会继续保留 B 的订阅。

这两个成员是 `std::optional<qint64>`，所以“没有值”和“有值且等于 0”不同。前者表示没有待办意图，后者明确表示需要发送取消；原有 `if (next)` 检查的是 optional 是否有值，因此 0 也能正常推进。

随后在 [chatconnection.cpp:449](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.cpp:449) 区分两类接收：`2132` 匹配当前在途目标后，调用 `finish_peer_status()`；新增 `2133` 分支校验正数目标和布尔状态，然后只发出页面信号：

```cpp
emit peer_status_received(peer_id, response.value("online").toBool());
```

**`2133` 不调用 `finish_peer_status()`。** 它没有完成任何请求，所以不能清除 `pending`，也不能推动 `queued`。头文件中的接口说明和“哪些推送没有 error 字段”的注释也随之更新。

通知通过现有合法帧处理后，会被原有接收计时逻辑记作服务端活动，不需要再加一套心跳计时器。

最后修改页面：[chatpage.cpp:224](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatpage.cpp:224) 的状态槽只接受当前有效目标：

```cpp
if (!connected_ || current_peer_ <= 0 || peer != current_peer_) return;
```

假设用户已经切到 C，而 B 的旧通知仍在网络途中，通知到达后因目标不匹配而被忽略；`peer_id=0` 的取消确认也不会把页面显示成某个用户离线。有效结果显示绿色“● 在线”或灰色“○ 离线”；失败时清除旧绿色，显示未知。

[refresh_peer_status():465](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatpage.cpp:465) 则在连接有效时统一提交 `current_peer_`，包括 0。原有 `select_conversation()` 仍然先保存旧草稿、切换对象、恢复新草稿，再调用刷新入口。因此切换聊天就替换订阅，清空选择就取消订阅；状态通知本身不修改消息、草稿或未读数。切到联系人或设置页面没有另行取消，当前订阅对应最后选中的私聊对象。

## 11. 把修改后的完整运行过程连起来

```text
A1 打开 B 的私聊
  → Qt 发送 2131(B)
  → A1 Session strand：队首校验身份和输入
  → Server strand：删旧订阅，登记 A1→B，读取快照
  → A1 Session strand：发送 2132，推进请求队列
  → Qt 显示当前在线状态

B 的首条连接认证成功
  → Server strand：在线连接数 0→1
  → 找出关注 B 的 A1
  → A1.deliver() 投到 A1 strand
  → 发送队列写出 2133(B, true)
  → Qt 自动显示在线

B 新增第二条连接：1→2，不通知
B 关闭其中一条连接：2→1，不通知
B 最后一条连接关闭或超时：1→0，通知离线

A1 切到 C
  → 2131(C) 替换订阅
  → B 的迟到结果不更新 C 的页面

A1 关闭
  → Session::stop()
  → Server strand：删除 A1 的订阅、在线项和连接表记录
```

从架构上看，本单元新增的是 **Server strand 拥有的订阅关系，以及从连接状态转换到目标 Session 发送队列的通知路径**。LogicRouter、数据库连接和线程数量保持原样，在线状态不落库；当前范围仍是单 ChatServer、每连接订阅一个目标，也没有新增好友权限检查。

实现时，本机 MSVC Release ChatServer、正式 Qt 客户端及基于当前 Qt 源码的界面观察程序构建通过。真实服务验证首连接上线、最后连接离线、多连接不误通知、重复/替换/取消订阅与连接注销；Qt 无需刷新自动更新，切换目标隔离旧结果，草稿保留。实际 45 秒空闲超时后自动显示离线，带活动订阅的正常停服后显示未知；查询失败重试使用注入业务错误验证。在线与离线界面截图已检查，临时账号、Token 和测试进程清理，原有服务状态恢复。

订阅是通知范围，不是隐私访问控制；当前没有全好友在线列表、跨服汇总、最后在线时间或离线通知重放，重新登录通过快照恢复当前状态。新版 Qt 与 ChatServer 需要配套更新。用户已验收单元 4，后续数据库恢复见[单元 5](unit-05-mysql-recovery.md)。
