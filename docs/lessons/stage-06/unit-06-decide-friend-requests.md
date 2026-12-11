# 阶段六单元 6：处理好友申请与事务保存好友关系

日期：2026 年 11 月 13 日。分支：`stage/06-history-friends`。状态：MSVC、Qt 构建与真实服务联调通过，待用户验收。

本单元接在单元 5 的通知之后，让接收方在“联系人 → 好友通知”中同意或拒绝申请。同意后，申请状态和好友关系共同保存；拒绝后，只保存拒绝状态。核心学习目标是：身份如何限制 SQL 操作、为什么两次写入需要事务，以及 Qt 为什么必须等待数据库确认。

阅读顺序：第 1 至 8 节解释首次提交 `4435b7d`，第 9 节解释随后按用户要求补充的双方多连接广播。首次实现只回复操作连接；当前实现已通过 `2073` 实时同步双方，并将通知查询扩展为本人发出与收到的申请。接口和数据结构的后续变化在第 9 节逐处说明，不把两个提交误认为一次改动。

## 1. 首次实现：从原来的缺口确定改动边界

单元 5 的 `FriendStore` 只有提交和读取接口。`friend_requests.status` 已允许 `pending / accepted / rejected`，但业务从未修改它；Qt 因此只有状态文字，没有处理按钮。已有联系人列表来自本地备注与最近联系，不是服务端好友列表。

首次实现先补存储，再接分发器，最后接 Qt。当时没有修改 Session、Server、登录初始化或原查询协议，也没有添加线程：

```text
Qt UI 线程
  ContactsPage 发出申请 ID 与处理动作
    → MainWindow 连接信号
      → ChatConnection 发送 2071，记录等待状态

处理连接的 Session strand
  → 既有请求队列 → 唯一逻辑线程
    MessageDispatcher：验证协议，处理人取 Session 身份
      → FriendStore：查权限、检查原状态、事务写入
      → 构造 2072 或 2099
  → 原 Session strand → 发送队列

Qt UI 线程
  ChatConnection 匹配结果
    → 完整记录进入 ContactsPage 原来的按 ID 更新入口
    → 结束等待，显示数据库确认的结果
```

Server 仍拥有唯一 MySQL 连接，FriendStore 仍借用它，MessageDispatcher 仍借用 FriendStore。业务 SQL 全部同步运行在唯一逻辑线程，预处理语句仍在启动构造阶段准备；Qt 的 socket、状态和页面全部留在 UI 线程。本单元增加的是存储能力和一条请求路径，所有权与线程边界保持原样。

## 2. 先分开“有方向的申请”和“双方共有的关系”

原申请表表示 `A → B`，反方向 `B → A` 是另一条申请。好友关系则表示 A、B 双方成为好友，不能因为申请方向不同而重复保存，所以新增 [004_friendships.sql](D:/cppsoft/codex/ChatGPT/UUchat/server/common/mysql/schema/004_friendships.sql)：

```sql
user_low_id BIGINT NOT NULL,
user_high_id BIGINT NOT NULL,
created_at TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
PRIMARY KEY (user_low_id, user_high_id)
```

写入时把两个 ID 排成较小在前、较大在后。例如用户 `10001` 和 `10002`，无论谁同意谁，主键始终是 `(10001, 10002)`。这一行代表双方共同的关系，不是只让其中一方拥有好友。

两个外键引用用户表，`CHECK (user_low_id < user_high_id)` 限制自我关系和反向存储，复合主键限制重复关系。`user_high_id` 另建索引，为之后从任一端查询关系准备；本单元不实现好友列表查询。创建时间记录关系首次建立的时刻，重复处理不会覆盖它。

表继续使用 InnoDB，与申请表相同，后面的事务才能统一提交或回滚两张表的修改。脚本保留已有数据，不修改 `003_friend_requests.sql`，也不改用户和消息表。

## 3. 扩展 FriendStore 的接口，再准备需要的 SQL

[FriendStore.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/FriendStore.h) 新增：

```cpp
std::optional<StoredFriendRequest> decide_request(
    std::int64_t recipient_id, std::int64_t application_id, bool accept);
```

参数中的 `recipient_id` 必须来自已认证身份；`application_id` 是被处理的申请，不是申请人 ID；`accept` 只表示本次希望同意还是拒绝。返回值复用完整记录 `StoredFriendRequest`，不另造一套状态对象：空值表示没有属于本人的这条申请，有值表示数据库确认的最终状态。SQL 故障仍用现有数据库异常传到业务边界。

为支持这个接口，头文件增加 3 个预处理语句成员，[FriendStore.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/FriendStore.cpp) 在构造函数中对应初始化：

| 成员 | SQL 的作用 |
|---|---|
| `find_received_request_` | 按接收人和申请 ID 查询完整记录，继续 JOIN 当前申请人用户名 |
| `update_request_` | 按申请 ID、接收人修改状态 |
| `insert_friendship_` | 插入排序后的用户对，已有相同主键时执行不改变数据的更新 |

查询中的关键条件是：

```sql
WHERE r.recipient_id = ? AND r.id = ?
```

即使 C 猜到了 A 发给 B 的申请 ID，用 C 的 Session 身份执行也查不到。修改语句继续带接收人条件，授权规则保留在真实 SQL 输入里，而不是只依赖页面是否显示按钮。

查到的 6 列继续调用原 `copy_request()`，返回对象拥有 ID 与字符串副本，不借用局部 `boost::mysql::results`。本次只增加 SQL 与调用，不改变已有提交、分页查询或记录字段。

好友关系写入为：

```sql
INSERT INTO friendships (user_low_id, user_high_id) VALUES (?, ?)
ON DUPLICATE KEY UPDATE user_low_id = user_low_id
```

同方向重复同意会在查状态时直接返回；这条“不改变数据的更新”主要处理反方向申请：A、B 已经有一条关系，再处理另一方向的申请时，该申请仍能变成已同意，但无需插入第二条关系，也不会重置原关系时间。

## 4. 沿 decide_request 的执行顺序理解事务

函数先取同一条连接，执行授权查询。没有记录就返回空；有记录则复制为局部 `application`。如果状态已经不是 `pending`，直接返回数据库原状态，不再写入。这个分支既支持重复同意、重复拒绝，也保留了判断相反操作冲突所需的信息。

仍为 `pending` 时，函数先把局部对象的目标状态设为 `accepted` 或 `rejected`。这只改内存副本，尚未通知 Qt，也没有承诺数据库已经保存。随后执行：

```cpp
database.execute("START TRANSACTION", result);
try {
    database.execute(update_request_.bind(
        application.status, application_id, recipient_id), result);
    if (accept) {
        const auto low = std::min(recipient_id, application.requester_id);
        const auto high = std::max(recipient_id, application.requester_id);
        database.execute(insert_friendship_.bind(low, high), result);
    }
    database.execute("COMMIT", result);
}
```

`START TRANSACTION` 开始本次事务。`UPDATE` 先修改申请状态；同意分支用新增的 `<algorithm>` 中的 `std::min/std::max` 排序用户 ID，再写关系；拒绝分支跳过关系写入。只有 `COMMIT` 成功返回，函数才把完整终态记录交给分发器。

事务的作用是原子性：在提交前，不能把第一次写入成功当成整个业务成功。假如 `UPDATE` 成功、`INSERT` 失败，必须撤销前者，保留原来的 `pending`；否则用户会看到已同意，却查不到好友关系。

为完成这个清理，函数在事务边界增加 `catch (...)`。它不把异常当作业务成功，而是用带错误码的 `execute("ROLLBACK", ...)` 撤销写入，然后用 `throw;` 重抛原异常。带错误码的重载避免回滚失败覆盖最初错误；如果回滚也失败，则关闭这条连接，避免后续业务继续使用可能尚未结束的事务。当前没有自动重连，连接失效后需要重启 ChatServer。

这里捕获所有异常是为了清理已经开始的事务；可解释的数据库错误仍只在分发器转换一次，没有每层吞错。`START TRANSACTION` 放在 `try` 前，因为开始事务本身失败时，尚未进入本函数的写入过程。

当前只有一个 ChatServer 逻辑线程，查状态到提交之间不会插入另一个业务操作。因此授权查询在事务前，未加互斥锁或行锁。这个前提不适用于多个服务进程共同处理同一条申请；将来扩展多写入方时，需要重新设计事务内的读取或条件更新，不能把本单元的串行假设直接照搬。

另外，网络在 COMMIT 响应途中断开时，服务端可能不知道提交是否已生效，错误响应不等于确定未保存。已有幂等处理和刷新查询用于确认结果，本次没有实现事务重试框架。

## 5. 分发器负责协议和冲突，存储只返回事实

[MessageDispatcher.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/MessageDispatcher.h) 增加请求 `2071`、响应 `2072`，以及 `1012`、`1013` 两个业务错误码。新请求正文是：

```json
{"application_id": 7, "action": "accept"}
```

拒绝时动作改为 `reject`。客户端不提供可信处理人身份；即使额外附带用户 ID，业务也不读取。

[MessageDispatcher.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/MessageDispatcher.cpp) 的 `dispatch()` 仍先检查认证，再由新增 switch 分支调用 `handle_decide_friend(request, *user_id, friends_)`。这里的 `*user_id` 是 Session 任务带来的身份副本。

处理函数按顺序解析 JSON，验证正 `int64` 申请 ID 和准确的 `accept/reject` 字符串，然后调用存储。错误语义为：

| 情况 | 返回 |
|---|---|
| JSON 错误、字段错误 | 沿用 `2099 / 1001`、`2099 / 1002` |
| 数据库操作失败 | 沿用 `2099 / 1011` |
| 不存在或不属于当前接收人 | `2099 / 1012`，不区分另一用户是否有这条申请 |
| 原终态与本次动作相反 | `2099 / 1013`，不覆盖原终态 |
| 首次处理或重复相同操作 | `2072` 成功，返回完整记录 |

例如记录已经 `accepted`，存储会原样返回；分发器比较返回状态和本次目标：再次 `accept` 成功，改成 `reject` 冲突。这使“不重复写数据库”和“怎样表达接口结果”分别留在合适的位置。

成功响应为：

```json
{
  "error": 0,
  "msg": "ok",
  "application": {
    "application_id": 7,
    "requester_id": 10001,
    "username": "alice",
    "greeting": "你好",
    "status": "accepted",
    "created_at": "2026-11-13 10:00:00.000000"
  }
}
```

`application` 复用 `friend_request_json()`，时间仍是原申请创建时间。新申请原有的单条分页大小检查已经按最长状态预留空间；处理响应外层比单条分页外层更小，不增加另一套限长规则。

首次实现的 handler 只返回帧，switch 把它包装成没有身份变更、没有在线投递动作的 `DispatchResult`。当时处理结果只回复操作连接；原 `2053` 只通知新申请，接收方的其他连接需要刷新。原查询只覆盖收到的申请，申请人不能靠它恢复自己发出的申请；第 9 节同时补齐广播与双向查询。

## 6. Qt 连接先保存“在等哪条结果”，再发请求

[chatconnection.h/.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.cpp) 同步增加协议常量，公开 `decide_friend_request(id, accept)`，并新增：

```cpp
struct FriendDecision {
    qint64 application_id;
    bool accept;
};
std::optional<FriendDecision> pending_friend_decision_;
```

原提交申请、分页、历史和文本发送的状态保持独立。由于错误 `2099` 只有请求类型，同一连接一次只等待一个 `2071`，避免无法判断错误属于哪条处理请求。

`decide_friend_request()` 检查已认证、没有在途处理、申请 ID 有效，随后记录这个结构体，发 `friend_decision_started()`，最后调用原 `send_frame()`。开始信号只表示等待，不改申请状态；网络发送失败继续走原 `fail()`，MainWindow 原来的断线连接会禁用页面操作。

收到 `2072` 时，`handle_frame()` 复用 `parse_friend_application()` 转换完整记录，再核对申请 ID 和预期终态。匹配成功后依次：

1. 清空 `pending_friend_decision_`，结束连接层的等待。
2. 发原有 `friend_application_received()`，让页面更新同一条记录。
3. 发 `friend_decision_finished()`，显示“好友关系已保存”或“已拒绝”，恢复操作。

非法或不匹配的成功响应仍按原协议错误路径结束连接，不能把别的申请结果放到当前行。收到归属 `2071` 的 `2099` 时，则清空在途处理，按存储失败、记录不可见或冲突显示对应中文提示，发结束信号；不清列表、不撤销认证，允许重试或刷新。

`reset()` 增加清空这个 optional，避免断线后残留等待状态，影响下次登录。`2072` 和处理错误均不推进好友查询游标，原来的自动分页规则保持不变。

## 7. 通知页的按钮状态与业务状态分开

[workspacepages.h/.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/workspacepages.cpp) 为 `ContactsPage` 增加 `friend_decision_requested(id, accept)` 意图、`set_friend_deciding()` 和两个布尔状态。原 `friend_syncing` 参数现在保存为成员，另用 `friend_deciding_` 表示等待处理确认。

`upsert_application()` 继续按申请 ID 定位、更新原行。仅 `pending` 行创建同意、拒绝按钮；每个回调按值保存申请 ID 与动作，不捕获局部记录引用，也不使用可能被换掉的列表项指针。按钮只发意图，不直接改数据库或写“已同意”。

成功响应仍进入这个原有更新入口。新记录为终态时，重建的卡片只有状态文字，没有处理按钮；沿用 `removeItemWidget()` 的延迟回收方式，避免删除仍在 Qt 视图中登记的控件。

已有行还增加一条与状态机一致的合并规则：如果本地已经确认终态，晚到的 `pending` 快照直接忽略。当前终态不能撤回，这样旧查询或旧 `2053` 不会把已同意恢复为等待处理，不需要为此增加版本号。

原 `set_connected()`、`set_friend_syncing()` 以及新增的 `set_friend_deciding()` 都调用 `update_friend_actions()`：

```cpp
const bool enabled = connected_ && !friend_syncing_ && !friend_deciding_;
```

它统一控制刷新和所有处理按钮；按钮用 `friendDecision` 属性标识，只遍历当前列表卡片。刷新期间暂不处理，处理期间暂不刷新，避免同时等待旧页面和处理确认，但文本聊天、收件补读和新申请推送仍可运行。新推送创建的按钮也按同一状态计算可用性。

`begin_session()` 在原清理列表基础上重置处理等待，再重置查询状态；断线仍保留已显示记录供查看。页面底部说明同步改为“同意后保存关系，好友列表同步后续接入”，不再声称接口尚未实现。

最后，[mainwindow.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/mainwindow.cpp) 增加 3 组连接：页面意图到连接方法，开始信号到禁用操作和等待说明，结束信号到恢复操作和结果说明。完整记录仍通过单元 5 已有的信号连接更新页面，LoginDialog 不需要新增调用。

因此一次同意的完整过程是：点击按钮发出 ID 和动作 → 连接记住在途请求 → Session 身份参与 SQL 查询 → 逻辑线程提交事务 → 响应投回原连接 → Qt 核对记录 → 原通知行显示终态。页面状态来自数据库确认，按钮状态来自连接与请求进度，两者职责不同。

## 8. 首次实现的使用与本机结果

本机已执行新增 `004_friendships.sql`。换数据库时，需要在启动新版 ChatServer 前执行它；构造 FriendStore 时会准备引用新表的语句，缺表会导致启动失败。数据库已启动时，可在项目根目录使用既有开发管理员配置执行：

```powershell
& .work/deps/mysql-8.4.7-winx64/bin/mysql.exe `
  "--defaults-extra-file=$PWD/.work/mysql-dev/admin.cnf" `
  --default-character-set=utf8mb4 `
  --execute="source server/common/mysql/schema/004_friendships.sql"
```

然后沿原方式启动 MySQL、Redis、GateServer 和新版 ChatServer，并运行新版 Qt。A 向 B 申请后，B 在“联系人 → 好友通知”选择同意或拒绝，等待说明变成服务器确认的结果。重新登录仍能查到终态。好友关系目前已在数据库保存，尚不会自动加载到联系人列表，现有按用户 ID 私聊也未增加好友限制。

本次 MSVC Release 与 Qt 构建通过。真实 Qt 与 MSVC 服务联调验证了确认前等待、同意保存、拒绝不建关系、身份隔离、重复与相反操作、反方向申请不重复建关系、写关系失败时回滚状态、失败后连接可用与恢复重试，以及重新登录恢复终态；旧 pending 快照不会覆盖已确认状态。运行界面截图已保存，临时用户、关系、申请、Token、故障约束和测试服务已清理。

首次提交尚未增加处理结果广播，这项缺口由下面的补充完成。好友列表查询、删除好友、撤回或重新申请仍不在本单元，私聊权限保持原样。

## 9. 后续补充：事务完成后同步双方全部在线连接

### 9.1 先让一条申请携带双方身份，再恢复双方视角的数据

用户指出 `2072` 只更新 B 当前连接。原记录仅携带申请人资料，直接推给 A 会把 A 自己显示为“申请人”，原查询也不能恢复 A 发出的申请。因此先修改存储记录和查询，再增加广播，最后接 Qt，而不是只增加一次 `deliver_message()` 调用。

[FriendStore.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/FriendStore.h) 的 `StoredFriendRequest` 追加 `recipient_id`、`recipient_username`；原 `username` 仍是申请人用户名。两端用户名都在存储对象中拥有副本，后续无需为生成通知再次查询用户。

对应地，[FriendStore.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/FriendStore.cpp) 的查重、分页和按 ID 授权查询都追加接收人 ID，并 JOIN 接收人用户表取得名字。3 条 SELECT 的列顺序一致，`copy_request()` 从复制 6 列扩展为复制 8 列。现有提交回查和处理查询因此都能返回双方资料，没有改变申请表结构。

分页查询的权限条件改为：

```sql
WHERE (r.recipient_id = ? OR r.requester_id = ?)
  AND r.id > ? ORDER BY r.id ASC LIMIT ?
```

`read_requests(user_id, cursor, limit)` 将来自 Session 的同一个 `user_id` 绑定两次，所以查询包含本人发出与收到的申请，第三方仍读不到。原申请 ID 升序、条数和帧体分页保持不变，读状态也不变。按 ID 处理申请的查询仍只允许 `recipient_id`，能查看自己发出的申请不等于能自己同意。

### 9.2 用 changed 区分首次提交和幂等确认

仅有完整终态记录，分发器无法判断“刚刚同意”还是“重试一个早已同意的请求”。因此新增：

```cpp
struct FriendDecisionResult {
    StoredFriendRequest application;
    bool changed;
};
```

`decide_request()` 改为返回 `optional<FriendDecisionResult>`。查到终态直接返回 `{原记录, false}`；事务 COMMIT 成功后才返回 `{新终态记录, true}`。返回时移动局部记录，因此补充 `<utility>`，不会把数据库字段视图交给异步任务。

原事务顺序与回滚逻辑完全保留。SQL 失败没有结果，重复相同动作只需要确认，只有首次成功的状态转换需要向其他连接广播。`changed` 不表示已送达，也不写入数据库。

### 9.3 先把一个投递动作扩展为列表，再产生两份 2073

原 [MessageDispatcher.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/MessageDispatcher.h) 的 `optional<PendingDelivery> delivery` 最多通知一个账号。本次增加 `<vector>`，将其改为：

```cpp
std::vector<PendingDelivery> deliveries;
```

`PendingDelivery` 本身不改，仍是一位接收用户及其协议帧。无投递对应空 vector，文本消息对应 1 项，好友处理对应 2 项，不需要新增广播服务。

这项前置改动需要同步调整调用点：[MessageDispatcher.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/MessageDispatcher.cpp) 的原文本 `2023` 返回单元素列表，新申请 `2053` 在首次创建时 `push_back()` 一个动作；[Session.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/Session.cpp) 的逻辑任务遍历列表，将每项移动给 `server.deliver_message()`，随后清空列表，再沿原路径把响应投回 Session strand。

投递仍发生在检查发送方是否停止之前，已提交的业务不会因操作窗口随即断开而取消通知。逻辑线程只提交异步动作，不访问在线索引；Server strand 按每个用户 ID 查出全部在线 UUID，再进入各自 Session strand 和发送队列。Server 的函数和索引结构无需修改。

接着新增 `kFriendDecisionNotification = 2073`。`handle_decide_friend()` 从只返回 `Frame` 改为返回 `DispatchResult`，各错误分支包装错误帧且保持投递列表为空。成功先构造原 `2072`，再按 `changed` 判断：

```cpp
if (decision->changed) {
    for (const auto user_id : {application.requester_id, recipient_id}) {
        result.deliveries.push_back(PendingDelivery{
            user_id, {kFriendDecisionNotification,
                      friend_request_json(application, user_id).dump()}});
    }
}
```

这两个用户 ID 都来自已授权数据库记录和 Session 身份，不接受客户端指定广播目标。一次事务产生两个用户级动作，Server 再各自展开成多连接投递。switch 必须直接返回完整结果，否则重新包装响应帧会丢掉投递列表。

重复相同动作仍回 `2072`，但 `changed=false` 不广播；相反动作先返回 `1013`，也不广播。回滚、越权或数据库失败同样不生成任何 `2073`。

### 9.4 用统一记录表示不同查看人的通知

`friend_request_json()` 新增 `viewer_id` 参数，在原记录字段中追加 `recipient_id`，并让协议中的 `username` 始终表示查看人的对方：

```json
{
  "application_id": 7,
  "requester_id": 10001,
  "recipient_id": 10002,
  "username": "bob",
  "greeting": "你好",
  "status": "accepted",
  "created_at": "2026-11-13 10:00:00.000000"
}
```

上例发给 A=`10001`，所以显示 B 的名字 `bob`；发给 B 时 ID 与状态相同，名字换成 A 的名字。`2073` 是主动通知，正文就是记录对象，没有 `error` 或 `application` 外层。`2072` 保留成功响应外层，其 `application` 也按 B 视角生成；`2053` 与 `2062` 使用相同转换。

新申请提交前的预估记录相应补上最大接收人 ID 与最坏用户名，按新字段重新检查单条页面是否超过 1024 字节；通知和处理响应外层更小，继续复用这个限制。旧版本存入的极限长度记录可能因字段增加超过分页上限，仍按原规则明确返回长度错误，不跳过它推进游标。无需修改数据库表或执行新迁移；新版协议需要 ChatServer 与 Qt 一起更新。

### 9.5 Qt 收到 2073 就更新记录，不要求本窗口发过请求

[friendapplication.h](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/friendapplication.h) 追加 `recipient_id`，并明确 `username` 是对方名字。[chatconnection.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.cpp) 增加 `2073` 常量，让它与 `2053` 共用记录解析和 `friend_application_received()` 信号。

`parse_friend_application()` 同时验证两端 ID 为不同的正整数，且当前已认证用户必须是其中之一，随后复制字段。`2073` 还要求状态已经是终态；它不依赖 `pending_friend_decision_`，所以 A 的窗口和 B 的其他窗口都能接收。它也不修改查询游标，不清除当前窗口等待的 `2072`。

这样 `2073` 先到时，当前 B 窗口可以先显示已确认的终态，但处理等待仍由自己的 `2072` 或 `2099` 结束。若 `2072` 先到，后到的广播仍只更新同一行。二者都表示数据库已提交，顺序无需假设。

最后改 [workspacepages.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/workspacepages.cpp) 的 `upsert_application()`：当 `requester_id == user_id_` 时是我发出的申请，对方 ID 取 `recipient_id`；否则是收到的申请，对方 ID 取 `requester_id`。头像与名称使用对方资料，标题标明方向，行数据额外保留方向供界面识别。发出申请显示“等待对方处理 / 对方已同意 / 对方已拒绝”，收到申请保持原状态文案。

处理按钮条件改为“收到且 pending”，发出申请永远没有同意、拒绝按钮。空验证消息也按方向显示。原按申请 ID 去重和终态不退回 pending 的规则继续生效，因此广播可以直接创建尚未显示的发出记录，或者覆盖旧行；晚到的旧查询页不会恢复处理按钮。底部说明同步更新为双方在线同步、离线登录恢复，MainWindow 原信号连接无需改变。

新申请 `2053` 仍只通知接收方，提交者的其他窗口可通过查询查看待处理的发出记录；处理完成的 `2073` 则一定面向双方全部在线连接。离线或错过广播时，两方现在都能通过原登录自动查询或手动刷新恢复终态。

### 9.6 补充后的完整流程与实际结果

```text
B1 发 2071 → Session 请求队列 → 唯一逻辑线程
  → 授权查询 → 事务修改申请并可选建关系 → COMMIT
  → 原请求确认 2072 → B1
  → changed=true 时产生两项 PendingDelivery
      → A 用户在线索引 → A1、A2…… → 2073
      → B 用户在线索引 → B1、B2…… → 2073

所有 Qt 窗口：按申请 ID 创建或更新通知，按当前身份显示方向
任一窗口离线：下次认证后 2061/2062 查询本人参与的记录，恢复数据库终态
```

本次 MSVC、Qt 构建与 4 个真实 Qt 窗口联调通过：A、B 各 2 个窗口同步同意结果，拒绝结果正确显示；广播先于确认、旧页面晚到均不重复或退回旧状态。重复、冲突和第三方操作不产生额外广播，事务失败不产生虚假通知，恢复后重试可同步。离线窗口重新登录恢复发出及收到的终态，原文本消息仍能推送到接收方全部在线窗口。界面截图已检查，临时数据、故障约束、Token 和测试服务已清理。

当前仍没有推送确认、后台重试、通知已读状态或好友列表自动加载。业务终态已持久化，断线补偿依靠查询；本次只补全单元 6 的结果同步，继续等待用户验收。
