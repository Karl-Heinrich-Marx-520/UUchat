# 阶段六单元 4：分页读取收到的好友申请

日期：2026 年 11 月 10 日。分支：`stage/06-history-friends`。状态：MSVC 构建和真实服务端核心联调通过，待用户验收。

本单元在上一个单元的提交功能之上，补齐“接收人读取申请”这条路径。用户已确定后续 Qt 入口采用 QQ 风格，放在“联系人 → 好友通知”；本次先提供真实列表数据，等同意、拒绝接口完成后再集中接入界面。

## 1. 从已有申请记录扩展读取路径

此前 `FriendStore` 只会检查目标、查重和插入。数据库已经保存申请，但接收人没有协议读取它。新接口复用 `friend_requests` 表与现有 `(recipient_id, id)` 索引，沿用如下路径：

```text
Session strand：解帧、请求排队、复制认证身份
  → 唯一逻辑线程：MessageDispatcher 校验并分发
      → FriendStore：在 Server 拥有的共用连接执行查询
      → MessageDispatcher：把查询结果装成有界页面
  → 原 Session strand：发送队列回包
```

没有新增服务、表、数据库连接或线程。Server 继续拥有连接、两个存储与分发器，Session 只借用分发器。新增代码先补存储的数据类型和查询，再定义页面协议及序列化，随后给已有提交路径补大小检查，最后接读取处理函数与分发分支。以下按这个依赖顺序解释。

## 2. 先定义一条列表记录，避免数据库视图逃出函数

在 [FriendStore.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/FriendStore.h) 增加 `StoredFriendRequest`，包含 `id`、`requester_id`、`username`、`greeting`、`status`、`created_at`。此前的 `FriendRequestResult` 只有申请 ID 和状态，适合提交确认；列表需要申请人资料和正文，因此单独定义读取结果，不把提交结果扩大成一组未使用字段。

所有文本使用 `std::string`，返回后独立拥有数据。头文件相应引入 `<cstddef>` 和 `<vector>`，并增加：

```cpp
std::vector<StoredFriendRequest> read_requests(
    std::int64_t recipient_id,
    std::int64_t after_application_id,
    std::size_t limit);
```

接收人必须由分发器提供认证身份；游标必须非负，数量由调用方限制。存储不解析 JSON，也不重新验证 Token。返回空 vector 代表这次确实没有记录，SQL 失败继续以异常交给协议边界转换。

## 3. 构造时准备 JOIN，调用时绑定身份和游标

类末尾新增 `select_requests_` 预处理语句，在 [FriendStore.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/FriendStore.cpp) 构造初始化列表中准备：

```sql
SELECT r.id, r.requester_id, u.username, r.greeting, r.status,
       DATE_FORMAT(r.created_at, '%Y-%m-%d %H:%i:%s.%f')
FROM friend_requests AS r
JOIN users AS u ON u.id = r.requester_id
WHERE r.recipient_id = ? AND r.id > ?
ORDER BY r.id ASC LIMIT ?
```

`r` 与 `u` 是表别名。JOIN 按申请人的用户 ID 找到 `users` 的账号资料，一次查询即可得到用户名，不逐条发起用户查询，也不在申请表中复制用户名。这里返回的是查询时的用户名，不是创建申请时的快照；没有查询邮箱或密码材料。

`r.recipient_id = ?` 是隐私边界，只返回当前用户收到的申请；`r.id > ?` 是排他的起点，`0` 表示从最早申请开始。排序和分页都使用申请 ID，不能用申请人 ID 替代，因为申请人的顺序不等于申请创建顺序。

本次不增加状态过滤。后续好友通知既要展示待处理项，也要展示已同意或已拒绝的记录，因此所有状态都保留。当前业务还只会创建 `pending`。

运行时 `read_requests()` 首先创建局部结果，再执行：

```cpp
connection_.native().execute(
    select_requests_.bind(recipient_id, after_application_id,
                          static_cast<std::uint64_t>(limit)), result);
```

3 个参数分别绑定接收人、排他游标和最多查询的行数。执行是同步的，期间占用唯一逻辑线程；网络 I/O 线程仍可处理其他连接事件。随后为 vector 预留行数，沿 SELECT 列顺序转换两个 ID，并将 4 个字符串视图复制到返回值。局部 `result` 销毁后，分发器仍能使用独立记录。

函数没有 UPDATE、DELETE 或事务操作，所以读取不代表已处理，也不会删除通知。

## 4. 先定义页面表示，让读取与保存检查共用同一编码

[MessageDispatcher.h](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/include/MessageDispatcher.h) 增加 `kReadFriendRequests = 2061`、`kReadFriendResponse = 2062`。请求为：

```json
{"after_application_id": 0, "limit": 20}
```

响应为：

```json
{
  "error": 0,
  "msg": "ok",
  "applications": [{
    "application_id": 7,
    "requester_id": 10001,
    "username": "alice",
    "greeting": "你好",
    "status": "pending",
    "created_at": "2026-11-10 12:00:00.000000"
  }],
  "next_application_id": 7,
  "has_more": false
}
```

[MessageDispatcher.cpp](D:/cppsoft/codex/ChatGPT/UUchat/server/ChatServer/src/MessageDispatcher.cpp) 增加 `friend_request_json()`，把一条存储结果转为上面 6 个字段；`serialize_friend_page()` 再生成完整页面及其 JSON 字符串。这两个函数只生成值，不访问数据库或 Session。正式读取和提交前预估共用它们，避免两处各自维护字段导致大小检查失真。

`application_id` 是记录 ID；错误回包中的 `request_id` 仍表示被拒绝的协议类型，例如 `2061`，两者不要混用。

## 5. 配套修改提交：原始字节限制不能保证响应装得下

原 `2051` 限制验证消息最多 256 个 UTF-8 字节，但字符串中的控制字符在 JSON 中可能转成更长的转义形式。读取还新增用户名、时间与页面外层字段，因此“输入帧合规、正文不超过 256 字节”并不能保证单条列表响应小于 1024 字节。

在 `handle_submit_friend()` 的字段和自申请检查之后、调用存储之前，构造一条仅用于大小计算的 `StoredFriendRequest preview`。申请 ID 与游标取最大 int64，时间使用固定 26 字符，状态采用最长的 `accepted`，用户名用 32 个需要 6 字节 JSON 转义的字符预留空间。数据库用户名最多 32 个字符，这个预留覆盖其 JSON 编码所需空间。

随后用正式序列化函数装成单条页，超过帧体上限就返回 `2099 / 1004`，不调用存储。`has_more` 取 `false`，因为它的文本比 `true` 多 1 字节。实际验证消息仍来自本次输入；预估字段不会被写进数据库。

调用存储时复用已经取得的 `greeting` 引用，原步骤注释依次后移。其余行为保持：允许空验证消息，原始 UTF-8 上限仍为 256 字节，重复申请仍不覆盖已有内容。大小检查发生在查重之前，因此即使已有申请，本次新提交的输入也必须满足大小条件。

这处检查保证按当前 schema 正常写入的新申请能单条读取；上一版本或外部 SQL 已经写入的超长记录仍由读取路径明确报错，不假定它们一定符合新限制。

## 6. 处理查询：多查一条，按实际返回数据推进游标

新增 `handle_read_friend_requests(request, recipient_id, friends)`，先解析 JSON，再校验 `after_application_id` 是非负 int64、`limit` 为 1 至 20。解析失败返回 `1001`，参数错误返回 `1002`，所有错误复用 `2099` 与现有错误生成函数。

接下来以 `limit + 1` 调用存储：

```cpp
rows = friends.read_requests(recipient_id, after_application_id, limit + 1);
```

多查 1 条是为了知道条数截页后是否仍有后续，最多查询 21 条。数据库异常只在此转换为 `1011`，不能把数据库不可用包装成空数组。

装页从一个空数组开始，初始完整响应的下一游标等于请求游标，`has_more=false`，因此没有记录时自然得到正常空页。逐行执行：先检查条数上限，再把记录临时加入数组，以该行 ID 生成候选响应，最后检查候选字符串字节数。

候选装得下时，用它替换 `body`；装不下时保留上一次成功的完整 `body`，退出循环。若连第一条都装不下，返回 `1004`，因为此时无法返回任何记录。临时数组可能已含超限行，但发送的是成功缓存的 `body`，不会发送失败候选。

例如查询结果 ID 为 `[7, 9, 12]`，前两条可以装入，加入 `12` 后超过 1024 字节，则响应只返回 `[7, 9]`，下一游标为 `9`，`has_more=true`。下次请求 `>9`，仍能取得 `12`。上一条成功候选在生成时已经知道还有后续，所以字节截页时无需额外修改它的标志。若 `12` 单条也超限，下一次明确报错，不能偷偷跨过它。

分页方向是升序补读。翻页期间新插入更大 ID，后面的请求可能读到它；这里没有创建多页固定快照。未来申请状态改变不会改变原 ID，所以只从旧游标向后补读无法刷新早先记录的状态，Qt 刷新通知时需要从 `0` 重查或结合后续状态结果更新，不能把新增游标当成状态变更游标。

## 7. 最后接入分发，身份边界仍在 Session

`dispatch()` 的统一认证检查保持原样，未认证 `2061` 直接返回 `1005`。认证后的 switch 新增：

```cpp
case kReadFriendRequests:
    return {handle_read_friend_requests(request, *user_id, friends_), std::nullopt};
```

即使请求额外写 `recipient_id` 或 `user_id`，处理函数也不会读取它们。真正的接收人是 Session 复制给逻辑任务的 `*user_id`。返回值没有身份变更或在线投递，沿原回包路径发给请求者。

完整执行顺序就是：B 的 Session 收到查询 → 在自身 strand 按序提交逻辑任务 → 分发器使用 B 身份 → FriendStore 查询 `recipient_id=B` 并复制字段 → 分发器装入有界页面 → 回到 B 的 strand → 原发送队列写出 `2062`。记录值随返回帧独立拥有内存，连接与存储继续由 Server 保活，没有新增异步引用。

## 8. 使用与本机验证结论

本次没有数据库迁移；已执行单元 3 的 `003_friend_requests.sql` 即可。沿用 Redis、MySQL 与业务服务启动方式，重新构建 ChatServer：

```powershell
cmake --build .work/build/ChatServer-mysql-msvc `
  --config Release --target ChatServer --parallel 4
```

认证后发送 `2061`，首次游标填 `0`，下一次使用成功响应的 `next_application_id`，并以 `has_more` 判断是否继续。不能根据返回条数是否等于 limit 判断结束，因为服务端可能先触发字节截页。

本机实际验证：MSVC Release 构建通过；真实 GateServer 注册登录后，经 ChatServer 保存离线申请并读取，用户名、申请人、正文、状态和时间正确。第三方无法用额外身份字段读取别人的申请，条数分页为 `2、2、1`，字节分页的帧体为 `877、878、252` 字节，申请没有遗漏。空页保留游标，重复读取不改变 `pending`，翻页期间新增申请可继续读取，服务重启后首个页面一致。

参数与 JSON 错误返回对应业务错误，新提交的转义超长输入在保存前被拒绝；外部写入的旧超长记录明确报错且不被跳过。数据库连接断开后返回 `1011`，认证 Session 仍可回显。临时账号、申请、Token 与测试服务已清理。

当前 Qt 尚未接入申请协议；后续按用户要求在“联系人 → 好友通知”提供列表和处理按钮。申请同意、拒绝、真正的好友关系、服务端头像和未读通知状态都不在本单元实现，不能把查询成功解释为已成为好友。
