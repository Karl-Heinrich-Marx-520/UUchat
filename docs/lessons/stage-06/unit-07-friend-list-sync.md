# 阶段六单元 7：查询真实好友并同步联系人

日期：2026 年 11 月 13 日。分支：`stage/06-history-friends`。状态：MSVC、Qt 构建及核心联调通过，待用户验收。

本单元从单元 6 的处理结果广播继续：同意申请已经在 MySQL 保存双方好友关系，`2073` 也能让双方在线窗口看到“已同意”，但联系人页还没有查询好友关系的入口。因此，之前的“通知变成终态”和“联系人中出现真实好友”是两件事，本单元补上后者。

核心目标是沿源码解释：一行无方向关系怎样转换成“我的对方”，认证身份怎样约束查询，分页结果怎样装入联系人，以及分页期间新增好友为什么需要从头刷新。

## 1. 先确定数据来源与原架构的缺口

单元 6 的 `friend_requests` 记录申请方向、验证消息和处理状态；`friendships` 记录真正建立的关系。不能直接把所有 `accepted` 申请当作好友列表，因为同一好友对可能存在两个方向的申请，申请时间也不是关系首次建立的时间。

原来的 `ContactsPage::begin_session()` 只恢复本地备注，`discover()` 只从聊天中发现对方。它们都不能证明数据库中有好友关系。`FriendStore` 当时也只有提交、读取、处理申请 3 类操作，没有读取关系的接口。

本次依赖变化是给既有 `FriendStore` 增加只读能力，再由 `MessageDispatcher` 增加一个请求分支；Qt 增加相应查询和显示状态。没有新增表、服务、数据库连接、线程或 Server 索引：

```text
Qt UI 线程
  LoginDialog 初始化主窗口 / 用户点击刷新 / 收到同意结果
    → ChatConnection 发送 2081

Session strand
  → 原请求队列 → 唯一逻辑线程
    MessageDispatcher：分页参数来自请求，当前用户来自 Session
      → FriendStore：在共用 MySQL 连接查询关系和对方用户名
      → MessageDispatcher：编码一页 2082
  → 原 Session strand → 发送队列

Qt UI 线程
  ChatConnection 收齐分页结果
    → MainWindow 连接信号
      → ContactsPage 更新好友资料和显示名
```

Server 仍拥有 MySQL 连接，FriendStore 和 MessageDispatcher 继续借用原有对象。Session 仍只管理连接、身份和异步队列，不保存好友列表，也不负责查询 SQL。业务 SQL 仍由唯一逻辑线程串行执行；Qt 的 socket、分页状态和所有控件仍只在 UI 线程访问。

## 2. 先补存储结果和接口，再准备双方向查询

在 [FriendStore.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/FriendStore.h) 增加 `StoredFriend`：

```cpp
struct StoredFriend {
    std::int64_t peer_id;
    std::string username;
    std::string created_at;
};
```

这里没有保存申请 ID 或申请状态。`peer_id` 是当前查看人的对方用户 ID，`username` 是对方当前用户名，`created_at` 是 `friendships` 中首次建立关系的时间。这 3 个字段拥有自己的值，不能把局部查询结果里的字符串视图直接交给后续 JSON 编码。

同一处声明增加 `read_friends(user_id, after_peer_id, limit)` 和成员 `select_friends_`。调用方传入认证身份和分页条件，返回 `std::vector<StoredFriend>`；空 vector 表示正常的空页，数据库错误仍通过原有异常边界返回，不能用空 vector 冒充成功。

随后在 [FriendStore.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/FriendStore.cpp) 的构造初始化列表中准备查询。预处理发生在服务启动构造阶段，与原申请 SQL 一样，后续调用只绑定参数并执行。新增 SQL 的完整结构是：

```sql
SELECT f.peer_id, u.username,
       DATE_FORMAT(f.created_at, '%Y-%m-%d %H:%i:%s.%f')
FROM (
    SELECT user_high_id AS peer_id, created_at
    FROM friendships
    WHERE user_low_id = ? AND user_high_id > ?
    UNION ALL
    SELECT user_low_id AS peer_id, created_at
    FROM friendships
    WHERE user_high_id = ? AND user_low_id > ?
) AS f
JOIN users AS u ON u.id = f.peer_id
ORDER BY f.peer_id ASC
LIMIT ?
```

假设当前用户是 `20`，数据库有 `(10,20)` 和 `(20,30)` 两行关系。第一个 SELECT 找“自己在较小 ID 一侧”的关系并返回 `30`，第二个 SELECT 找“自己在较大 ID 一侧”的关系并返回 `10`。合并后统一按 `peer_id` 排序，结果是 `10、30`。只查询其中一个方向会漏掉一部分好友。

这两个方向在已有 `user_low_id < user_high_id` 约束下互斥，一行不可能同时匹配两边；唯一用户对也由原主键保证，所以使用 `UNION ALL`，无需再让 UNION 对相同好友去重。两边分别使用原表的低 ID 和高 ID 查询入口，具体执行计划仍由 MySQL 决定，本单元没有把查询可用等同于大数据量性能验证。

`JOIN users` 在关系转换成对方 ID 后再补用户名。关系创建时间来自 `f.created_at`，不是账号注册时间，也不是申请提交时间。

接着实现 `FriendStore::read_friends()`，其执行顺序是：

```cpp
boost::mysql::results result;
connection_.native().execute(
    select_friends_.bind(user_id, after_peer_id, user_id, after_peer_id,
                        static_cast<std::uint64_t>(limit)), result);
```

前两个参数对应第一分支，接下来的两个对应第二分支，最后一个对应 LIMIT。同一认证用户和同一游标必须绑定两次，不能只给某个方向加游标。之后按 SELECT 的列顺序复制 `peer_id、username、created_at`，装入 vector 返回；局部 `result` 随函数返回销毁，返回数据仍有效。

## 3. 存储可读之后，增加协议与分发分支

在 [MessageDispatcher.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/MessageDispatcher.h) 新增 `kReadFriendsRequest = 2081` 和 `kReadFriendsResponse = 2082`。请求只需要分页参数：

```json
{"after_peer_id":0,"limit":20}
```

响应示例：

```json
{
  "error":0,
  "msg":"ok",
  "friends":[
    {"peer_id":10,"username":"alice","created_at":"2026-11-13 10:00:00.000000"},
    {"peer_id":30,"username":"bob","created_at":"2026-11-13 10:05:00.000000"}
  ],
  "next_peer_id":30,
  "has_more":false
}
```

这里的游标是对方用户 ID。`2061` 的申请 ID、`2031` 的消息 ID 和 `2081` 的用户 ID 分别描述不同集合，不能互相代用。`after_peer_id = 0` 从头查询，后续严格取大于游标的对方 ID；`limit` 为 `1` 至 `20`，空页保留原游标并返回 `has_more:false`。

在 [MessageDispatcher.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/MessageDispatcher.cpp) 先增加 `serialize_friends_page()`，统一生成数组、游标和 `has_more`，使试装时计算的字节数与最终响应使用同一种表示。之后增加 `handle_read_friends()`，最后把它接到 `MessageDispatcher::dispatch()` 的 switch：

```cpp
case kReadFriendsRequest:
    return {handle_read_friends(request, *user_id, friends_), std::nullopt};
```

进入这个分支前仍经过原认证检查。这里的 `*user_id` 来自 Session 为本次逻辑任务携带的身份副本，客户端即使额外填写别人的 `user_id`，也不会改变查询人。新查询不改变 Session 身份，不产生 PendingDelivery，因此结果只有正常响应，使用原连接的发送队列返回。

`handle_read_friends()` 先解析 JSON，再验证非负 int64 游标和条数。输入错误沿用 `2099 / 1001、1002`，未认证沿用 `1005`。数据库查询只在业务转换边界捕获 `boost::system::system_error`，转为 `2099 / 1011`；没有在存储层再包一层相同捕获。

查询时调用 `friends.read_friends(user_id, after_peer_id, limit + 1)`。多取一条用于判断后面还有没有记录，并不表示这一页可以多返回一条。之后逐条试装 JSON，同时满足条数和 `1024` 字节帧体上限：

```cpp
page.push_back(/* 当前好友的 3 个字段 */);
auto candidate =
    serialize_friends_page(page, row.peer_id, page.size() < rows.size());
```

只有 `candidate` 未超长，才把它移动赋给 `body`。例如放入第 8 条后超长，`body` 仍保存第 7 条成功时的整页，游标也仍是第 7 条的 ID；下一页便会重新读到第 8 条，而不会跳过。上一轮已看见后续记录，所以保留的 `body` 中已经带 `has_more:true`。

如果单条记录本身装不进一页，返回 `1004`，不跳过它推进游标。当前注册用户名已有长度限制，这个分支主要避免外部或旧数据超长时产生不合法帧。本次没有新增写入规则或数据库迁移。

## 4. 协议确定后，让 Qt 独立管理一次好友列表查询

新增 [friendcontact.h](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/friendcontact.h)，用 `FriendContact { peer_id, username, created_at }` 承接网络数据，并在客户端 CMake 源文件列表中登记。它表示好友资料，与 `FriendApplication` 的申请记录、`ChatMessage` 的正文分开，页面不需要读取 JSON 或协议编号。

随后在 [chatconnection.h/.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.cpp) 增加相同的 `2081/2082` 编号、公开入口 `sync_friend_list()`、私有的请求/解析函数，以及 4 个查询状态：

| 状态 | 作用 |
|---|---|
| `friend_list_cursor_` | 本轮最后完整确认的对方 ID |
| `friend_list_syncing_` | 是否已有查询链在运行 |
| `friend_list_refresh_pending_` | 运行期间是否又收到从头刷新的要求 |
| `pending_friends_` | 本轮已经验证、尚未交给页面的临时资料 |

这些都是 Qt UI 线程内的普通状态，不增加锁或网络线程。原收件、历史和申请查询继续拥有各自的状态，不因好友列表正在加载而停止。

空闲时调用 `sync_friend_list()` 会检查认证状态，将游标设为 `0`，清空临时资料，设置正在查询并发出 `friend_list_sync_started()`。`request_friend_list_page()` 随后发送 `after_peer_id` 与 `limit:20`，不提前修改游标。MainWindow 收到开始信号后禁用“刷新好友”按钮并显示加载提示。

`handle_frame()` 只在已认证、好友列表正在查询且收到成功 `2082` 时，进入 `handle_friend_list_page()`。后者先验证这一页是数组、`has_more` 是布尔值、对方 ID 严格递增且不是自己，用户名和关系时间是字符串，再检查 `next_peer_id` 恰好等于本页最后一个 ID。`has_more:true` 的页面必须有记录，防止下一请求重复使用不前进的游标。

整页验证通过后，才把本页追加到 `pending_friends_` 并推进 `friend_list_cursor_`。如果还有下一页，继续请求；只有收齐且不需要重查，才结束查询并发出 `friend_list_received()`，把完整资料交给页面。这样即使后续某页失败，也不会把半份列表当成完整结果展示。

对应 `request_id:2081` 的 `2099` 只停止本次查询、丢弃临时列表并发出失败信号，保留认证连接和页面已有好友；用户可以点击“刷新好友”从 `0` 重试。非法服务端帧仍沿用原协议失败逻辑结束连接，它与正常业务错误是两条不同路径。

`reset()` 同步清除这 4 个状态，避免重新登录沿用上一账号游标或临时好友资料。

## 5. 为什么收到同意结果时不能只继续当前游标

先有查询能力，再在 `handle_frame()` 的两个已有入口补上自动刷新：当前连接成功收到 accepted 的 `2072`，或者任一连接收到 accepted 的 `2073`，都调用 `sync_friend_list()`；拒绝不触发。`2062` 的历史申请页仍只更新通知，不逐条触发好友查询。

此处不直接拿申请记录插入联系人，因为申请只说明一个关系变更事件，完整好友资料仍从关系表读取。这也让登录恢复和在线更新走同一条读取路径。

假设这一轮已经读到对方 ID `500`，此时新建立的好友是用户 `100`。直接继续 `WHERE peer_id > 500` 永远读不到 `100`，因此 accepted 事件要求的是“从头刷新”，不是“再取下一页”。

但也不能立刻把游标清零并再发一个并行请求。旧 `2082` 仍可能在网络途中，而当前协议只有请求类型，没有每次请求的序列号，连接无法可靠地把两条查询链的响应分开。当前实现保留一条链：

```cpp
if (friend_list_syncing_) {
    friend_list_refresh_pending_ = true;
    return;
}
```

在途时只记录重查意图，仍顺序读完旧链。旧链到最后一页时，如果该标志为真，就清除标志、将游标设为 `0`、丢弃旧轮临时结果，再开始新一轮，期间不发布旧轮资料。多个同意事件先合并成一个布尔标志，无需再引入定时器、线程或任务抽象。

当前处理窗口可能既收到 `2073` 又收到 `2072`；它们都能触发刷新，最终按用户 ID 更新同一联系人，不会重复创建行。重复事件有可能带来额外查询，本单元优先保持请求归属清楚，没有为节省一次小查询新增事件去重系统。

## 6. 最后把网络资料接入联系人，保留本地备注

原来的 `names_` 既承接本地备注，也承接临时显示名。如果只用网络用户名覆盖它，好友刷新就会把用户保存的备注冲掉。因此在 [workspacepages.h/.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/workspacepages.cpp) 先分开两类来源：`remarks_` 保存当前账号的本地备注，`friends_` 保存服务端确认的完整好友资料，`names_` 继续保存最终显示名。

`begin_session()` 先清空旧账号的 3 个映射和列表，再从原来的 `contacts/<user_id>` 配置分组读取备注，填入 `remarks_` 并调用现有更新入口。新登录尚未收到服务端结果时，这些条目仍只是本地联系人。

`upsert_contact()` 随后统一计算显示优先级：

```cpp
const auto display_name = remarks_.value(
    peer_id, friends_.contains(peer_id) ? friends_.value(peer_id).username : name);
```

有本地备注就显示备注，否则已有好友用服务端用户名，其他情况使用调用方提供的临时名称。现有按 ID 查找或新建列表行的逻辑继续复用，不因不同来源重复建联系人。列表项新增“是否好友”的数据标记，并在文字中显示“好友”或“本地 / 最近联系”；更新后按当前搜索内容重新计算可见性。

`replace_friends()` 只接收完整成功的列表。它先替换 `friends_`，再重新计算已显示条目的身份和名字，并加入此前没有的好友。该函数不清空本地备注或最近联系人，空好友列表也不会把它们删除。查询失败不调用它，因此原资料仍可查看。

界面不把服务器的排序强制变成所有来源混合后的列表排序：原有本地条目保留位置，新好友加入已有列表；分页顺序和用户可见的混合列表顺序是两个概念。

`select_contact()` 根据 `friends_` 显示好友身份、真实用户名和关系建立时间，资料标签使用普通文本；已是好友时禁用“申请添加好友”。`save_contact()` 仍只写原 QSettings 分组，同时更新 `remarks_` 后调用同一个显示入口；网络用户名不会被写进备注文件。

本次增加联系人页的“刷新好友”按钮与加载提示，好友列表和“好友通知”各自刷新，互不共用游标。`set_friend_list_syncing()` 负责列表按钮和提示；`set_connected()` 在断线后禁用网络刷新并保留本次联系人。列表双击新增同一个 `chat_requested(peer_id)` 入口，原“发消息”按钮继续复用该信号。

在 [mainwindow.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/mainwindow.cpp) 增加信号连接：页面刷新意图接 `sync_friend_list()`，查询开始/失败信号接状态提示，完整成功信号接 `replace_friends()`。原来的 `name_changed → ChatPage::set_peer_name` 会同步更新聊天显示名，原来的 `chat_requested → ChatPage::open_peer` 则负责真正打开私聊；好友查询本身不会为每位好友提前创建聊天会话。

最后在 [logindialog.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/logindialog.cpp) 的认证成功回调中，把 `sync_friend_list()` 放在主窗口 `show_for_user()` 初始化之后，与收件补读、申请查询并列调用。顺序不能反过来，否则新数据可能被页面初始化清除。

## 7. 串起登录恢复与在线同意两条流程

登录时，Qt 收到 `2012`，先为当前账号清理旧页面、恢复本地备注，再发 `2081`。Session 按既有队列把请求和身份副本交给唯一逻辑线程；分发器用该身份调用 FriendStore，SQL 合并两个关系方向并关联用户表，分发器装入一页后返回 `2082`。Qt 验证并累积每页，直到完整结束，再让联系人页标注好友并应用备注优先级。

在线同意时，单元 6 的事务与投递路径保持不变：关系保存成功后，`2073` 广播到双方在线连接，当前处理连接另有 `2072`。本单元只在这些 accepted 结果后请求重新读取关系；空闲就立即查，在途就登记重查。联系人资料最后仍来自 `2082`，而不是客户端假定点击按钮已经成功。

对象关系保持清楚：Session 拥有连接身份，FriendStore 读取数据库事实，MessageDispatcher 定义协议输出，ChatConnection 管理一次网络查询，ContactsPage 管理好友资料与本地显示，MainWindow 连接各层信号。打开好友私聊后仍使用原有 `2021/2022/2023` 路径，本单元没有改变发送权限。

## 8. 使用与实际验证结论

本机继续使用原 MSVC ChatServer 构建目录和 Qt Kit。更新 ChatServer 与 Qt 后，登录自动加载好友；打开“联系人”可看到身份标记和关系资料，“刷新好友”可手工重查，选择联系人后点击“发消息”即可打开私聊。已有 `004_friendships.sql` 仍是关系表来源，本单元没有新建表脚本。

本次实际完成 MSVC ChatServer 与正式 Qt 客户端构建，以及真实 MySQL、Redis、MSVC 业务服务和 2 个独立 Qt 进程的核心联调。认证身份隔离、关系两个方向、空页、条数和字节分页正常；双方同意后自动出现好友，分页期间新增的低 ID 好友经重查后出现；拒绝不进入好友，备注在刷新及重新登录后保留，从联系人打开私聊后能收发消息，换账号清空旧状态。另用模拟的 `2081` 业务错误响应确认旧列表保留、认证连接不中断且可手工重试，该项不作为本次真实数据库故障验证。界面截图已检查，临时数据、Token 和测试服务已清理。

当前没有删除好友、分组、好友在线状态、关系增量版本或本地好友缓存；已知用户 ID 之间的私聊仍不要求好友关系。跨多页查询不是数据库的一致性快照，收到 accepted 后的从头刷新解决已知新增事件越过游标的问题；未收到推送时仍可手工刷新或重新登录恢复，既有无推送确认和后台重试的限制保持不变。

本单元完成后停在这里，等待用户阅读和验收，不继续扩展下一项业务。
