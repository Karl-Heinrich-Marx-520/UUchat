# 阶段六单元 10：让多个写入连接安全并行

日期：2026 年 11 月 13 日。分支：`stage/06-history-friends`。状态：MSVC 构建和双 ChatServer 并发验证通过，待用户验收。

本单元把原计划的“好友申请并发事务”和“消息、申请 ID 分页顺序”合并处理。此前单元 9 只让查询与写入分别使用独立的 `LogicContext`；写入仍只有一个 Context，所以好友申请依靠单写入 strand 串行，消息 ID 也自然按单连接的写入顺序产生。下一步若允许多个写入 Context，或者运行多个 ChatServer，每个写入者就会拥有独立的 MySQL 连接，原先依靠单写入者形成的顺序不再成立。

本单元不创建线程池或 Router，也不改变当前 Server 的 Context 数量。它先把正确性放进 MySQL 事务，使多个独立写入连接可以遵循同一套锁顺序。验收目标是：同一用户参与的消息写入按提交顺序分配 ID；重复提交同方向好友申请只创建一条记录；相反决定同一申请只有一个终态获胜，且好友关系与申请状态一起提交；没有共同用户的写入仍能同时进行。

## 先建立事务对象

新增 `server/ChatServer/include/WriteTransaction.h` 与 `server/ChatServer/src/WriteTransaction.cpp`，并把两者加入 `server/ChatServer/CMakeLists.txt`。它们成为消息和好友存储可以共同使用的最小事务工具。

旧的 `MessageStore::save_message()` 依次执行“检查接收人”和 `INSERT`，依靠 MySQL 自动提交。好友申请提交也依次执行“查询是否存在”和“插入”。这两段代码在单写入 Context 内安全，是因为该 Context 的 strand 不会让另一个写入业务插入到两个 SQL 之间；若两个独立连接并发执行，就可能同时通过“尚不存在”检查并重复插入，或者让先取得低消息 ID 的事务晚于高 ID 事务提交。

`WriteTransaction` 借用一条 `MySqlConnection`，并用 `committed_` 表示本事务是否已成功提交：

```cpp
WriteTransaction::WriteTransaction(MySqlConnection& connection)
    : connection_(connection) {
    connection_.native().execute("START TRANSACTION", result);
}
```

构造函数开始事务。之后调用方在同一连接上执行的锁定读取与写入都属于这个事务，直到 `commit()` 成功或对象销毁。连接必须由当前调用独占，并且比事务对象活得久；现有 `LogicContext` strand 已保证一条连接不会被同一个 Context 的两个业务同时使用。

`lock_users()` 把两个用户 ID 排序，以相同顺序锁住 `users` 表中的主键行：

```cpp
const auto [low, high] = std::minmax(first_id, second_id);
database.execute(lock_user.bind(low), result);
if (low != high) {
    database.execute(lock_user.bind(high), result);
}
```

存储对象准备的 `lock_user_` 语句是 `SELECT id FROM users WHERE id = ? FOR UPDATE`。第一个用户行不存在时函数返回 `false`；两个 ID 相同时只锁一次；第二个用户不存在时也返回 `false`。排序解决了双方反向发起操作的锁顺序冲突：A 给 B 发消息与 B 给 A 发消息都会先锁较小 ID，再锁较大 ID。任一业务返回前，事务对象仍持有这些锁。

`commit()` 只有在 SQL `COMMIT` 成功后才设置 `committed_ = true`。若函数提前返回或 SQL 抛出异常，析构函数会尝试 `ROLLBACK`；回滚失败则关闭连接，避免下一条业务误用仍处在未结束事务中的连接。这里没有在每个 Store 重复编写回滚分支，也没有吞掉原始 SQL 异常；异常仍交给原有业务分发边界转换成协议错误。

## 消息写入：先串行化接收方，再分配游标 ID

`MessageStore` 原有的 `find_recipient_` 改为 `lock_user_`，并在 `save_message()` 中新增事务流程。执行顺序现在是：

```text
构造 WriteTransaction
→ 按 ID 顺序锁 sender 和 recipient
→ INSERT 并取得 last_insert_id
→ COMMIT
→ 返回 message_id
```

接收方不存在时，锁定读取返回空值，函数提前返回；事务析构时回滚。成功时，代码先把 `last_insert_id()` 保存到局部变量，再提交，最后才把该 ID 返回给 `MessageDispatcher`。因此协议确认与在线推送仍然发生在提交之后，客户端不会拿到尚未提交的消息 ID。

为什么要在 `INSERT` 前锁用户行？`messages.id` 同时是离线补读和历史分页使用的游标。如果两个事务都写给同一接收人，较低 ID 的事务若还未提交，较高 ID 的事务却先提交，客户端用高 ID 作为游标后，之后的 `id > cursor` 查询就会永久越过那个迟到提交的低 ID。现在每次消息写入都先取得双方用户行锁，并持有到提交；同一接收人参与的第二个事务必须等第一个提交后才能执行 `INSERT`，所以同接收人的 ID 顺序与提交顺序一致。私聊双方的消息也因共享用户行而按事务顺序进入数据库。

锁的范围是具体用户行。两笔消息若没有共同用户，就不争同一把用户行锁，MySQL 可以让它们并行执行。相应代价是热点账号的消息写入会依次完成；本单元优先保证现有 ID 游标语义正确，后续若需要让单一热点接收人也并行写入，需要重新设计游标或引入独立序列，不能简单删掉这把锁。

## 好友申请提交：用账号行解决“查再插”的竞争

`FriendStore` 构造函数把原来的 `find_recipient_` 改为 `lock_user_`，并增加 `lock_received_request_`。`submit_request()` 现在先启动事务、按 ID 顺序锁住申请双方，再查询同方向申请：

```cpp
WriteTransaction transaction(connection_);
if (!transaction.lock_users(lock_user_, requester_id, recipient_id)) {
    return std::nullopt;
}
database.execute(find_request_.bind(requester_id, recipient_id), result);
```

如果记录已经存在，函数复制数据库字段，提交只读事务，然后返回 `{application, false}`。如果不存在，持锁插入并回查完整记录，提交成功后返回 `{application, true}`。原有 `created` 语义没有改变：分发器只在 `true` 时产生 `2053` 通知。两个 ChatServer 同时提交同方向申请时，后取得用户锁的事务会在前一个提交后才进行“是否存在”查询，因此会读取并返回同一申请 ID，而不会重复插入或重复触发新建通知。

好友申请 ID 也用于“我的好友通知”分页游标。用户行锁让任何涉及同一用户的新申请按事务顺序分配 ID 和提交，避免高 ID 先提交后被查询游标越过。反向申请涉及相同两名用户，也遵循同一锁序，但数据库仍允许它拥有独立申请记录，原有产品规则不变。

## 好友申请处理：锁内重新读取，决定唯一终态

处理申请需要解决另一个竞争：两个连接可能分别请求同意与拒绝。`decide_request()` 保留事务外的 `find_received_request_`，它只用接收方身份和申请 ID 定位申请，并取出申请人 ID；这一步不使用查询到的 `pending` 状态来决定结果。随后函数开启事务，锁住双方用户行，再通过 `lock_received_request_` 执行 `FOR UPDATE OF r`，重新读取并锁定当前申请记录。

这个顺序有两层作用。先锁用户再锁申请，与提交申请使用相同的用户锁顺序，避免一个路径先持申请行、另一路先持用户行而形成反向等待。锁定重读则保证等待中的事务使用最新状态：第一个连接把 `pending` 改成 `accepted` 或 `rejected` 并提交后，第二个连接继续执行时读到终态，不会沿用事务外的旧结果再次更新。

重读后若状态已经不是 `pending`，函数提交这个不修改数据的事务，并返回 `{application, false}`。若仍是 `pending`，函数先更新状态；只有同意时才按较小、高 ID 插入好友关系；两项写入处于同一事务，最后一次 `COMMIT` 一起生效。返回的 `changed=true` 只会出现在提交成功之后，因此 `MessageDispatcher` 仍只对真正首次改变状态的操作广播 `2073`。失败时事务回滚，既不保留半条好友关系，也不会向在线连接广播未提交结果。

原有错误映射、协议字段、好友关系唯一键和通知路径没有变化。改动集中在 Store 与事务工具，没有把数据库锁逻辑挪到 `Session`、`Server` 或 `MessageDispatcher`。

## 架构边界和验证结果

对象所有权保持原样：每个 `LogicContext` 拥有自己的 MySQL 连接与 Store；Store 借用连接；一次 Store 写入在栈上创建 `WriteTransaction` 并独占该连接，函数返回时事务对象提交或回滚。锁只在单次事务期间存在，不新增全局互斥量、共享 Store 或后台线程。当前单个 ChatServer 仍只有一个写入 Context；本单元没有声称它已能在单进程内同时运行多个写入任务。这里用两个真实 ChatServer 实例和各自独立的写入连接，直接验证数据库层的跨连接正确性，为下一单元加入可配置的多个写入 Context 建立依据。

2026 年 11 月 13 日，MSVC Release 构建通过。双 ChatServer 连接同一 MySQL 数据库的针对性验证通过：两实例合计建立 4 条独立 ChatServer 数据库连接；同接收人的竞争消息按提交次序取得 ID，使用第一条消息 ID 查询时能读到第二条；重复好友申请只保存一行并返回同一申请 ID；同一申请的相反决定只有一个成功，最终状态与好友关系记录一致；分别锁住不相关用户时，两笔写入可同时等待，释放其中一把锁后对应事务先完成，而另一笔仍保持等待。临时账号、Token、行锁和测试服务已清理，未改动数据库 schema、Qt 或阶段出口记录。

本单元尚未验证高并发吞吐，也没有实现连接池、自动重连、锁等待超时策略或跨 ChatServer 在线通知路由。数据库事务解决的是持久化写入竞争；每个 ChatServer 的 `sessions_` 与在线索引仍只知道本进程连接。下一单元再把单个 Session 使用的读写入口合并为 `LogicRouter`，并允许配置多个逻辑写入 Context；不能把本次两个进程的测试解读为已经具备分布式在线路由。
