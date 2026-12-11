# 单元 12：从公开用户查询到好友申请

本单元让已经登录的用户按用户 ID 或完整用户名找到一个真实账号，然后复用现有好友申请流程。对方可以离线，查询结果来自 MySQL 的 `users` 表。用户名精确匹配且区分大小写；本单元不做模糊搜索或分页，也不增加表、线程和连接。

本次先完成了一个独立的前置调整，再增加搜索。前置提交 `39879a8` 保留用户手动删除 `LogicRouter::join()` 的修改，移除 main 中的旧调用，并修订单元 11 的退出说明；用户搜索建立在这个版本上。下面先解释收尾调整，再从数据、资源装配、协议处理到 Qt 调用，按依赖顺序展开。

## 1. 先完成 Router 的析构收尾调整

原先 `LogicRouter.h` 对外提供 `join()`，`main.cpp` 在 `io_pool.stop()` 后调用它，Router 析构又调用一次。用户已经删除公开接口，并让 `LogicRouter.cpp` 中的析构函数直接等待内部池：

```cpp
LogicRouter::~LogicRouter() {
    pool_.join();
}
```

因此配套删除 main 中的 `logic_router.join()`，也删除“Logic workers joined”这条提前宣告逻辑池已回收的日志。当前 main 在 `io_pool.stop()` 返回后，只报告 I/O 已停止、逻辑 worker 将在 Router 析构时回收，随后检查 I/O worker 保存的异常，再结束作用域。

这里有两个不同的生命周期问题。第一，正常退出时，为什么能先离开 I/O 收尾？现有 `Session::dispatch_next()` 提交业务时会持有 I/O work guard，业务完成后把 guard 随结果一起投回 Session strand。即使 Session 已停止，返回回调仍要执行并释放 guard；因此正常路径的 `io_pool.stop()` 会等这些业务往返结束，才回收 I/O worker。第二，Router 为什么还必须写析构体？它的成员按声明逆序销毁，`contexts_` 先于 `pool_` 销毁；析构体中的 `pool_.join()` 在成员销毁之前运行，保证 worker 不再借用即将释放的 Context。

这次改变的是收尾接口，正常业务的请求路径、轮询和 strand 没有改变。同步 SQL 的强行取消和异常退出模型也没有在这里扩展；正常退出仍会等在途 SQL 返回。原单元 11 文档第 7 节已经同步说明当前版本。

## 2. 先给搜索一个只返回公开资料的数据入口

此前 Qt 的“添加联系人”只是收集一个 ID，并保存本地条目；全局用户搜索只显示尚未接入的提示。好友申请接口虽然能检查对方账号是否存在，但用户没有办法先按用户名查出对方 ID。搜索需要补足的正是“输入 → 查询真实账号 → 展示公开身份”这段路径。

GateServer 已有 `UserStore`，但它服务于注册和密码校验，查询记录包含密码派生材料。本单元在 ChatServer 增加 `include/UserDirectory.h` 和 `src/UserDirectory.cpp`，让公开资料查询有自己的返回类型和 SQL 范围：

```cpp
struct PublicUser {
    std::int64_t user_id;
    std::string username;
};
```

`user_id` 是数据库分配的账号 ID，与连接级 UUID 不同。`username` 是自有字符串，返回对象不依赖 SQL 结果的生命周期。这里没有邮箱、密码盐、密码摘要或 Token，后面的协议序列化也只需要这两个字段。

`UserDirectory` 的构造函数接收 `MySqlConnection&`，保存引用并准备两个语句：

```cpp
SELECT id, username FROM users WHERE id = ?
SELECT id, username FROM users WHERE username = ?
```

ID 已有主键，用户名已有唯一索引，因此每种查询最多得到一条记录，不需要分页或新增索引。`?` 是参数位置，实际值通过 `statement.bind(...)` 传入，不把用户输入拼接为 SQL。用户名匹配沿用 `users` 表现有的 `utf8mb4_0900_bin` 排序规则，搜索层不转成小写、不使用 `LIKE`，也不去掉输入两端的空格。

沿 `find_by_id()` 看一次真实调用：

```cpp
boost::mysql::results result;
connection_.native().execute(select_id_.bind(user_id), result);
return copy_user(result);
```

调用者已在所属 Context 的 strand 内，`execute()` 同步使用该组连接，直到查询返回。随后内部辅助函数 `copy_user()` 检查结果：空行集返回 `std::nullopt`；有记录则按 `SELECT` 的列顺序取 `row[0]` 和 `row[1]`，把它们转换成 `PublicUser`。其中 `std::string(row[1].as_string())` 在局部 `result` 销毁前复制字符串，避免把数据库结果视图带出函数。

`find_by_username()` 的执行顺序相同，只是绑定完整用户名；它不会尝试把数字字符串转成 ID。数据库异常在这里继续向外传播，下一层有足够业务上下文，可以把它转换成“用户查询不可用”；没有记录则保持普通的空结果。

## 3. 把目录装配进每一个 LogicContext

目录需要连接，但不应自己再开一条。`LogicContext.h` 因此包含 `UserDirectory.h`，并在已有消息、好友存储之后、分发器之前声明 `storage::UserDirectory users_`。对应的构造顺序为：

```cpp
database_(mysql_config),
messages_(database_),
friends_(database_),
users_(database_),
dispatcher_(tokens_, messages_, friends_, users_)
```

这段初始化既表达依赖，也决定生命周期：先有 `database_` 才能准备目录的 SQL，先有 `users_` 才能让分发器借用它；逆序析构时，分发器先销毁，再销毁目录和其他存储，最后释放数据库连接。目录没有裸线程或自己的连接池。

为了接收这个对象，`MessageDispatcher.h` 增加 `UserDirectory` 前置声明，将构造函数最后一个参数扩展为 `storage::UserDirectory& users`，并新增引用成员 `users_`；`MessageDispatcher.cpp` 的初始化列表只保存该引用。Session 的构造函数、`dispatch()` 参数和业务结果类型都无需增加参数。

单元 11 的 Router 本来就会创建 N 个完整 Context，所以这次每组自动多出一个属于本组的目录。架构变化只发生在 Context 内：

```text
LogicRouter
  ├─ Context 0 strand → Dispatcher 0 → UserDirectory 0 ─┐
  │                                  MessageStore 0 ─┼→ MySQL connection 0
  │                                  FriendStore 0 ──┘
  └─ Context 1 strand → Dispatcher 1 → UserDirectory 1 ─┐
                                     MessageStore 1 ─┼→ MySQL connection 1
                                     FriendStore 1 ──┘
```

同一组所有同步数据库操作继续由该 Context strand 串行保护，不同组仍能并行查询和写入。没有共享一个跨组的目录，也没有重新引入 read/write 分类。最后将两个新文件加入 `server/ChatServer/CMakeLists.txt` 的 `ChatServer` 源文件清单，使 MSVC 目标编译并链接这个实现。

## 4. 在现有认证分发之后增加 2101/2102

存储和资源装配完成后，才给客户端提供协议。`MessageDispatcher.h` 增加 `kSearchUserRequest=2101`、`kSearchUserResponse=2102` 和 `user_directory_unavailable=1014`；`dispatch()` 在现有 switch 中增加一条分支：

```cpp
case kSearchUserRequest:
    return {handle_search_user(request, users_), std::nullopt};
```

它仍处于已有的认证检查之后，因此未认证请求收到 `2099/error=1005`，不会执行查询。返回值没有新的认证身份或 `PendingDelivery`，因为查询公开资料既不改变本连接身份，也不通知对方。

请求与成功响应的正文如下，ILV 帧头和 1024 字节正文上限沿用已有实现：

```json
{"type":"id","query":"10001"}
{"type":"username","query":"alice"}
```

```json
{"error":0,"msg":"ok","found":true,"user":{"user_id":10001,"username":"alice"}}
{"error":0,"msg":"ok","found":false,"user":null}
```

两种查询都用字符串承载 `query`，由 `type` 指定解释方式。例如用户名恰好为 `"12345"` 时，`type="username"` 查询这个名字；`type="id"` 查询账号 ID `12345`。服务端不会自动猜测，也不会在一种查询失败后悄悄尝试另一种。

`handle_search_user()` 在 `MessageDispatcher.cpp` 中按以下执行顺序工作。

首先解析 JSON，在输入边界把解析异常转换成 `invalid_json=1001`。随后检查正文为对象，`type` 和 `query` 为字符串；这能在读取 `get_ref<const std::string&>()` 之前拒绝错误字段类型。

然后解释类型。ID 分支新增 `<charconv>`，用 `std::from_chars()` 将十进制字符串转换为 `std::int64_t`。检查转换错误、是否消费整个字符串以及结果是否大于 `0`，因此溢出、尾部杂字符、空字符串或非正数都收到 `invalid_payload=1002`。用户名分支要求非空且不超过 `32` 个字节；不符合两种类型的请求也返回 `1002`。注册只允许 3 至 32 个 ASCII 字母、数字或下划线；搜索接受较短且不存在的名字时，可以正常返回未找到，无需重复注册的所有规则。

第三步才访问数据库：

```cpp
std::optional<storage::PublicUser> user;
try {
    user = type == "id" ? users.find_by_id(id) : users.find_by_username(query);
} catch (const boost::system::system_error&) {
    return error_response(request.id, ErrorCode::user_directory_unavailable,
                          "user directory unavailable");
}
```

`UserDirectory` 提供数据，业务层决定错误语义。数据库故障会生成 `2099`，其中 `request_id=2101`、`error=1014`；不会把故障说成“没有这个账号”。这只是当前请求失败，不会取消 Session 的认证，客户端可以保留连接和输入。没有自动重连数据库，连接已失效时仍需恢复服务后重新查询。

最后初始化 JSON `result=nullptr`；有记录时只填入 `user_id` 和 `username`，再用 `user.has_value()` 生成 `found`。账号离线与否不参与查询，不访问 `online_sessions_`，不要求对方先建立 TCP 连接。现有注册约束下，单个公开用户结果可以装入一个帧体，因此无需引入分页。

## 5. 搜索沿用 Session 的异步往返

本单元没有修改 Session，但理解新接口应当把调用串起来。Qt 发出 `2101` 后，Session 的现有解码器提取完整帧并放入请求队列。当前没有业务在途时，`dispatch_next()` 取队首、通过 Router 选一个 Context，复制当前认证身份，持有 `self` 和 I/O work guard，再把任务投到 Context strand。

实际执行发生在逻辑 worker：Context 调用自己的 Dispatcher，认证门槛通过后进入搜索函数，并同步等待本组 MySQL 连接。完成后得到一份自有帧数据，没有目录结果视图，也没有对方 Session 指针。

外层任务仍按原流程把结果投回当前 Session strand。在该 strand 内，Session 将 `2102` 或 `2099` 加入发送队列，再推进下一条请求；队列确保 socket 同时只有一次异步写。搜索没有增加新的线程切换，也不会让逻辑线程直接读写 Session 状态。

因此这次新增业务所需的服务依赖停留在 Dispatcher 和 Context 内；从 Session 看，它仍然只知道“提交一个请求，收到一个 DispatchResult”。这也是前面封装分发器与 Router 后，新增查询不再反复扩展 Session 参数的实际收益。

## 6. Qt 先接协议状态，再把搜索接到界面

### 6.1 ChatConnection 负责一次搜索的请求与结果

`client/UUchat/chatconnection.h/.cpp` 增加与服务端对应的两个编号、`search_user(type, query)`、开始/完成/失败三个信号，以及 `std::optional<UserSearch> pending_user_search_`。`UserSearch` 保存本次的类型和原始输入；没有引入跨页面共享的用户缓存。

`search_user()` 先确认连接已认证且当前没有搜索在途，再做直接影响提交的输入与编码长度检查。ID 使用 Qt 的整数转换并核对输入只含十进制数字，用户名按 UTF-8 字节长度限制；没有通过的输入直接发出 `user_search_failed()`，不发送网络请求，也不关闭连接。通过后先保存 `pending_user_search_`，再发出开始信号，最后用已有 `send_frame()` 编码并交给 Qt socket。

全连接一次只等待一个搜索，是因为 `2099` 只携带请求类型，不能区分多条同时在途的 `2101`。它和历史、发送、好友申请各有独立状态，因此其他请求和推送仍可正常处理。

`handle_frame()` 增加两处处理。错误分支遇到 `request_id=2101` 时，只清本次搜索状态并发出失败信号，恢复界面操作。成功分支核对 `found`、`user` 的结构、正数 ID 和用户名，并与保存的查询条件匹配：按 ID 搜索时返回 ID 必须一致，按用户名搜索时名字必须一致。随后先清在途状态，再发出 `user_search_finished(found, peer, username)`。未找到是正常的完成结果，不走断线处理。

最后，原有 `reset()` 补上清除 `pending_user_search_`，使旧连接的查询上下文不会进入新登录。客户端的这些状态仍只由 Qt UI 线程访问，没有新增网络线程。

### 6.2 ContactsPage 拥有搜索面板及当前动作目标

`workspacepages.h/.cpp` 给联系人页增加一个由页面持有的 `QDialog`。构造函数在原联系人和通知控件之后创建类型选择、查询输入、查找按钮、状态、结果和申请按钮。结果标签使用普通文本，用户名不会被当成富文本解析。这里的控件指针只负责界面，搜索协议仍在 `ChatConnection`。

页面增加的三个状态有明确分工：`search_peer_` 保存当前结果的目标 ID，`user_searching_` 表示等待搜索响应，`search_applying_` 表示这个面板发出的好友申请仍未完成。`update_search_actions()` 统一据此控制操作：未连接或有请求在途时不能改写查询；只有存在有效目标、不是自己且真实好友列表中尚无此人时，才能申请。

原 `add_contact()` 删除“输入 ID → `save_contact()`”的行为，改为调用 `open_user_search()`。它和会话/联系人搜索框的回车入口共用同一个对话框。带关键词打开时只预填输入，保留明确的类型选择，由用户点击查找；在途时重新打开则保留原条件。关闭对话框只隐藏，当前连接仍会处理已经发出的结果。

输入或类型变化触发 `clear_search_result()`，将 `search_peer_` 置 `0`、清除结果并刷新按钮。因此“找到 B → 输入改成 C → 立即申请”不会把申请误发给 B。点击查找也先清旧结果，再发出包含类型和原始输入的 `user_lookup_requested()`。

网络开始信号进入 `set_user_searching()`，锁定输入并显示进度。成功进入 `show_user_search_result()`，恢复编辑，把公开 ID 与用户名显示在独立结果区域；未找到、本人和已有好友分别显示对应提示。这个函数不调用 `upsert_contact()`，因此搜索一个用户不会把他加入本地联系人或好友列表。业务失败也恢复编辑，保留输入供修改或重试。

点击“申请添加好友”时，页面先记住当前结果 ID，收集验证消息；弹窗期间可能有网络事件，因此确认后核对连接和目标仍有效、好友关系尚未建立，再置 `search_applying_=true`，发出原有的 `friend_request_requested(peer, greeting)`。没有新增好友提交协议。

`finish_search_application()` 只在这个面板正在等待申请时更新说明并恢复操作。申请成功代表申请已保存，真实好友关系仍由 `2072/2073` 和 `2081/2082` 更新。原有 `replace_friends()` 在装入完整好友列表后也调用 `update_search_actions()`，使对方同意后搜索面板的申请按钮随关系变化禁用。

最后补齐账号边界：`set_connected(false)` 隐藏独立搜索对话框、撤销结果并禁用操作；`begin_session()` 在新账号初始化时再隐藏面板、清输入、清目标和在途展示状态。前者防止主窗口退出后还留下独立搜索窗口，后者防止换账号复用旧动作目标。服务端搜索业务错误没有触发断线，因此不会走这段清理。

### 6.3 MainWindow 只连接入口与结果

`mainwindow.cpp` 原先对全局用户搜索显示“尚未接入”的状态栏文字，现在将该意图连接到 `ContactsPage::open_user_search()`。页面的带类型查询信号调用 `ChatConnection::search_user()`，连接的开始、完成和失败信号再更新页面，不把帧编号放进控件回调。

好友申请仍使用现有提交函数和信号。main 在确认提交后显示等待状态，无法提交时让搜索面板恢复操作；成功和业务失败都同步交给 `finish_search_application()`。页面用自身的等待状态判断是否消费这个提示，联系人卡片原有的申请入口仍可继续使用。

`client/UUchat/README.md` 同步改为真实的搜索入口、协议和申请流程，并保留本地筛选与服务器搜索的区别。Qt 新功能全部在已有源文件中，因此不需要修改客户端 CMake 源文件清单。

## 7. 把最终流程复述一遍

```text
联系人“添加联系人”／搜索框回车
  → 搜索面板：选择 ID 或用户名，输入查询，点击查找
  → ChatConnection 保存本次查询，发送 2101
  → Session 请求队列 → LogicRouter 选 Context
  → Context strand → Dispatcher 认证检查 → UserDirectory
  → 本组 MySQL 连接查询 users，只复制公开字段
  → 2102／2099 回 Session strand → 发送队列
  → ChatConnection 匹配并结束本次查询 → 搜索面板展示
  → 用户确认申请 → 原有 2051/2052 保存申请
  → 原有 2053 推送对方，后续处理结果更新真实好友列表
```

架构上增加的是每组 Context 的公开用户查询能力，原有 I/O、逻辑资源所有权和在线投递边界保持不变。数据上增加的只是查询结果与本次查询状态，数据库没有新增表或列，也不会因为搜索保存一条好友关系。

## 8. 使用与实际验证

启动步骤和连接配置沿用现有 MySQL、Redis、GateServer、ChatServer 与 Qt 配置；本单元没有数据库迁移。需要更新 ChatServer 与 Qt。登录后打开“联系人 → 添加联系人”，选择“用户名”或“用户 ID”，点击查找，再从结果提交好友申请。好友与最近联系的本地筛选仍可直接输入，回车才打开服务器搜索。

2026 年 11 月 15 日，MSVC Release 服务端和正式 Qt 客户端构建通过。真实服务验证了认证门槛、离线账号的两种精确查询、数字用户名、大小写、不存在用户、错误输入和公开字段范围；两个独立 Qt 进程完成搜索、提交申请、接收实时通知、同意后更新好友列表，并验证旧结果失效、本人禁用和换账号清理。实际数据库连接失效返回 `1014`，Qt 恢复搜索操作且保留认证连接；界面截图已检查。析构收尾复验确认服务会等待在途写入完成后正常退出。临时账号、Token、锁与测试服务均已清理。

当前只支持精确搜索，没有模糊匹配、批量结果或搜索频率控制。数据库连接失效后没有自动重连；搜索接口允许本人返回公开资料，但 Qt 禁止向自己提交申请。本单元完成后停在这里，等待用户验收。
