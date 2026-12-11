# 阶段六单元 2：Qt 接入双向历史，加载更早消息

日期：2026 年 11 月 10 日。分支：`stage/06-history-friends`。状态：客户端构建与真实服务端核心联调通过，待用户验收。

本单元接在单元 1 的服务端历史查询之后，只完成客户端入口、分页进度、消息合并和阅读位置保持。读完应能解释：同一条连接怎样同时承载聊天和历史查询，为什么历史进度按私聊保存，旧记录怎样与已有消息合并，以及补入旧消息后怎样保持正在阅读的气泡。

## 1. 从现有缺口确定对象职责

上一单元已经提供 `2041/2042`，可查询自己与指定用户的两个方向，并按消息 ID 从新到旧分页。但 Qt 仍只会自动补读 `2031/2032` 收件消息，完整历史菜单只显示“尚未接入”的提示，所以重新登录后看不到自己以前发出的内容。

本次沿现有结构接线，不增加线程、数据库表或新的服务端模块。`LoginDialog` 仍拥有 `ChatConnection` 和主窗口，主窗口拥有页面，聊天页拥有每条会话的消息与草稿，`MessageView` 只展示这些数据。连接、信号回调和界面状态全部在 Qt UI 线程访问，没有跨线程共享游标的问题。

依赖按下面顺序补齐：先让连接能够请求并解释一页历史，再让会话保存分页进度和合并结果，随后把按钮与菜单接入主窗口，最后修改气泡视图保持阅读位置。已有的发送、推送和收件补读都复用原连接。

| 状态 | 放在哪里 | 原因 |
|---|---|---|
| 全账号收件游标 `inbox_cursor_` | `ChatConnection` | `2031/2032` 跨所有发送方自动补读，沿用原实现 |
| 当前等待的历史请求 `pending_history_` | `ChatConnection` | 需要匹配成功页，并知道错误属于哪个对方 |
| 各私聊的历史进度 | `ChatPage::Conversation` | A 的翻页不能改变 B 的查询上界 |
| 当前阅读锚点 | `MessageView::display()` 的局部值 | 只服务一次视图重建，不是业务或网络进度 |

## 2. 连接先保存请求上下文，再发送一页

在 [chatconnection.h](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.h) 增加 `read_history(peer_id, before_message_id)`、`is_history_loading()`，以及成功、失败 2 个信号。成功信号同时带对方 ID、消息数组、下一游标和 `has_more`，页面不需要读取 JSON。

连接的新增成员是：

```cpp
struct HistoryRequest {
    qint64 peer_id;
    qint64 before_message_id;
};
std::optional<HistoryRequest> pending_history_;
```

这里保存的是正在等待的请求，不是所有会话的长期进度。未提交时 `optional` 为空，提交时记录对方和本页的排他上界，收到结果后清空。字段的默认状态已经足够，构造函数不需要增加初始化工作。

在 [chatconnection.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatconnection.cpp) 增加协议常量 `2041/2042`，`read_history()` 检查已认证、没有其他历史请求、对方与游标有效，然后执行：

```cpp
pending_history_ = HistoryRequest{peer_id, before_message_id};
return send_frame(kReadHistoryRequest, QJsonObject{
    {"peer_id", peer_id}, {"before_message_id", before_message_id}, {"limit", 20}});
```

先登记请求，再把帧交给原来的 Qt 发送缓冲。函数返回时尚未收到历史，真正接收发生在后续 `readyRead`。首次上界为 `0`，表示最新页；以后使用该私聊已经完成页面的游标。`20` 是请求条数上限，实际页面还受服务端 1024 字节限制。

为什么全连接一次只等一条历史请求？成功页带 `peer_id`，但错误 `2099` 只有 `request_id: 2041`，没有对方或请求序号。同时提交 A、B 两条历史请求后，错误无法确定属于谁。当前用一个在途请求消除歧义，不提前扩展服务端协议。它只限制历史请求，发送消息和收件补读使用不同请求类型，仍可同时进行。

## 3. 完整解释响应后，才通知页面提交进度

原 `read_frames()` 继续承担半帧、多帧和 JSON 解码。它取出完整响应后调用 `handle_frame()`，本次在已认证且存在 `pending_history_` 的条件下，把成功 `2042` 交给新增的 `handle_history_page()`。

这个函数先复制请求上下文，核对响应对方、数组和 `has_more`，再沿服务器返回的降序消息逐条转换。关键部分是：

```cpp
auto last_id = request.before_message_id;
// 每条记录要求 id > 0，且 last_id 非 0 时 id < last_id。
const bool own = sender == user_id_;
messages.push_back(ChatMessage{id, sender, own ? request.peer_id : user_id_,
    row.value("text").toString(),
    own ? ChatMessage::Status::Saved : ChatMessage::Status::Received});
last_id = id;
```

首请求的 `0` 不作为真实 ID 比较；一旦读入第一条，后面必须严格递减。下一次请求则从原上界开始比较，防止服务器返回已经越过的页。发送方必须是自己或对方，正文必须是字符串；这是解释本协议所需要的边界。

历史响应没有逐条 `recipient_id`，因为本页已经固定双方。发送方是自己时，接收方就是请求中的对方，复用 `Saved`；否则接收方是当前认证用户，复用 `Received`。因此不需要新增一套历史消息类型，现有左右气泡和“已保存 / 已接收”文案都能使用。`Saved` 只表示数据库已有记录。

整页转换完成后，还要确认 `next_before_message_id` 等于最后一条 ID；空页保持原请求游标，且不能同时声称 `has_more=true`。确认后执行：

```cpp
pending_history_.reset();
emit history_page_received(request.peer_id, messages, last_id, has_more);
```

先释放在途状态，页面收到信号后即可正确更新按钮。消息是独立的 `ChatMessage` 值，页面把它们复制到自己的会话容器；没有借用接收缓冲地址。与收件补读不同，这里不根据 `has_more` 自动提交下一页，而是等用户再次点击。

错误路径也在 `handle_frame()` 接入：当 `2099` 的 `request_id` 为 `2041` 时，取出原请求对方、清空在途状态、发出 `history_failed(peer, reason)`。业务错误保留认证连接；页面尚未提交新游标，所以下次可原位重试。非法协议仍走原有 `fail()` 结束连接。`reset()` 也新增清空 `pending_history_`，避免新连接继承旧请求。

## 4. 会话拥有进度，历史只合并一次再刷新

在 [chatpage.h](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatpage.h) 的 `Conversation` 中新增：

```cpp
qint64 history_cursor = 0;
bool history_loaded = false;
bool history_has_more = true;
QString history_error;
```

`history_loaded` 区分“还没查”和“已经查过空页”；`history_has_more` 决定能否继续向前；`history_error` 留住该私聊自己的失败提示。它们随原 `conversations_` 一起归聊天页所有。新登录沿用 `begin_session()` 的清空行为，自然重置所有私聊进度，不额外维护第二份映射。

公开的 `load_history(peer_id)` 先检查连接与在途状态，再找到该会话；已经查到最早则直接返回，否则清除旧错误，用 `conversation.history_cursor` 调用连接接口。此时不修改游标，避免把“请求已经发出”误当成“这一页已经成功收到”。

[chatpage.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/chatpage.cpp) 构造函数连接成功信号时，先循环 `append_message(message, true)`，再写入该对方的游标、已加载和剩余页状态。当前页面仍是该对方才重新渲染，后台页面只更新数据。由信号携带的 `peer` 决定归属，而不是用此刻的 `current_peer_`，所以等待期间切换到 C，不会把 A 的响应装进 C。

原 `append_message()` 已经按消息 ID 使用 `lower_bound` 插入。本次只增加 `historical` 参数及相应分支：

```cpp
if (!inserted && (historical || message.status == ChatMessage::Status::Received))
    return false;
// 历史不更新本地接收时间，也不增加未读。
if (historical) return inserted;
```

收到的新历史仍按 ID 插入升序容器，重复历史直接略过；发送确认仍允许补齐已有记录的状态。列表摘要始终取 `messages.back().text`，不会用刚返回的较旧正文覆盖最新消息。历史也不会把后台会话自动选中。

历史循环暂不逐条渲染，整页合并后统一调用 `render_conversation(true)`，再刷新筛选和按钮。这既避免一页重建多次气泡，也让视图只需要恢复一次阅读位置。原发送确认、推送、收件补读仍省略第二参数，保留原行为。

例如已有收件 ID 为 `[10, 12, 14]`，第一历史页返回 `[15, 14, 13]`，合并后是 `[10, 12, 13, 14, 15]`，历史游标为 `13`。虽然界面里已经有 `10`，下一页仍请求 `<13`，以找回尚未加载的自己发出的 `11`。不能用界面最小 ID 或最新推送 ID 代替本页游标。

## 5. 把现有业务意图接到真实入口

聊天页新增历史状态标签 `historyStatus` 和按钮 `loadOlderMessages`，位于消息区上方。按钮与菜单都发出已有的 `history_requested(current_peer_)`。在 [mainwindow.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/mainwindow.cpp) 中，保留聊天页向主窗口转发意图的连接，只将原状态栏占位提示改为：

```cpp
connect(this, &MainWindow::history_requested, chat_page_, &ChatPage::load_history);
```

因此 UI 不知道帧编号，主窗口保留统一业务接入口，分页状态继续由聊天页管理。`update_controls()` 综合当前私聊进度与连接的在途状态，显示首次加载、加载中、继续加载、全部加载或失败提示。等待 A 时全连接的历史按钮禁用，仍可切换会话、发送消息；发送自身原有的等待确认限制不变。

历史失败回调只写原请求私聊的 `history_error`，不动消息与游标。切回该私聊仍能看到失败原因，重新点击会清除提示并使用原游标。断线则通过已有连接状态通知禁用历史入口。

两个“清空本地展示”菜单原来各自直接删消息。本次合并调用 `clear_conversation(peer)`，同时清空消息、未读与该私聊历史进度，恢复默认摘要，然后更新界面。这样清空后可以从最新页重新加载，不会因旧的“已全部加载”状态而被禁用。历史在途时暂不允许清空，避免旧响应提交到刚重置的进度；草稿和数据库记录仍保留。全账号收件游标不随单个私聊的清空而重置。

## 6. 重建气泡时，保持同一条消息的视口位置

原 [messageview.cpp](D:/cppsoft/codex/ChatGPT/UUchat/client/UUchat/messageview.cpp) 每次重建后都用延迟回调滚到底部，适合较短的实时聊天，但用户加载更早消息后会立刻失去正在阅读的位置。只保留滚动条旧数值也不够：在上方插入内容后，同样的数值指向另一条消息。

因此 `render_conversation()` 与 `MessageView::display()` 增加默认关闭的 `preserve_position` 参数。开启时，在删除旧气泡前找到第一个仍与视口相交的消息行，保存其 `messageId` 和相对于视口的 `y`。重建的每个消息行也写入同一属性，布局完成后按 ID 找回它：

```cpp
scroll->setValue(scroll->value()
    + row->mapTo(viewport(), QPoint()).y() - anchor_y);
```

例如旧气泡顶部为 `-20`，新增消息使它移动到 `280`，则滚动条增加 `300`，让它重新回到 `-20`。保存消息 ID 而非旧控件地址，是因为旧气泡控件已经销毁。找不到锚点时回退到旧滚动值；首次空会话也可走此路径。

为使坐标有效，构造布局时设置 `QLayout::SetMinAndMaxSize`，重建后调用 `rows_->activate()`，让内容尺寸与滚动范围及时更新，然后在 `QTimer::singleShot(0, this, ...)` 中恢复位置。联调曾发现单靠延迟回调会早于最终布局而产生偏移，这一配套调整解决了实际观察到的问题。

同一轮事件可能连续触发多次显示，旧的“滚到底部”回调不能覆盖新的历史锚点。因此新增 `display_revision_`，每次重建递增，回调捕获本次值，执行时若已不是最新显示则退出。回调以视图为 Qt 上下文，视图销毁后不会继续访问它。

聊天页收到普通新消息时也会检查是否已离开底部超过 `24` 像素：向上阅读时启用保持位置，在底部时继续跟随最新消息。历史页始终启用保持位置；切换会话仍按原行为滚到底部。搜索框的 `textChanged` 因 `render_conversation()` 新增了布尔参数，改用无参调用的 lambda，避免将搜索信号的字符串参数接到布尔参数。

## 7. 串起一次完整的运行过程

用户打开 A 的私聊并点击按钮，页面取 A 的 `history_cursor`，连接先记录 `(A, cursor)`，再发送 `2041`。服务器沿单元 1 的 Session → 逻辑线程 → MessageStore 路径查询，返回降序 `2042`。

Qt 的 `readyRead` 解帧，连接完整核对页面并转换消息，清除在途状态，再发出含 A 的成功信号。聊天页按 ID 将消息插入 A 的升序容器，略过与收件补读、实时推送重叠的记录，随后提交 A 的下一上界。当前仍显示 A 才重建气泡，并按消息 ID 恢复阅读锚点。`has_more=true` 时等待下一次点击；为 `false` 时禁用继续加载。

等待期间到达的 `2022/2023` 仍由原分支处理，不推进历史游标。即使用户切换到 C，历史请求上下文和 A 的会话进度都不改变，A 的结果也不会影响 C 的翻页。整个过程中只有网络操作异步等待，界面数据仍在同一个 Qt 线程顺序修改；本单元没有新增 strand、互斥量或工作线程。

## 8. 使用、验证结论与当前边界

按原步骤启动 MySQL、Redis、GateServer 和 ChatServer，打开 Qt 并登录。选择已有私聊，或通过用户 ID 发起私聊，点击上方按钮；先取最近页，再逐页向前加载。需要恢复自己发出的旧内容时使用这个入口，全账号收件补读仍使用左下方按钮。

本机实际验证：Qt 6.11.0 现有 Kit 构建通过；客户端连接真实 MSVC 服务端完成 5 页双向历史，消息按 ID 有序去重，会话游标独立，切换等待不串页，历史不增加未读或覆盖较新摘要。加载期间发送确认、实时推送与旧页交错时，原可见气泡及像素位置保持；业务错误保留连接与游标并可重试，空页、清空后重载与重新登录正常。窗口截图已检查，临时数据及测试服务已清理。

当前进度仅存在本次登录内存中，消息没有本地缓存；仍按已加载内容重建气泡，未做大量历史的虚拟列表。尚未展示数据库时间、持久化已读状态或自动发现只包含自己发出记录的会话，知道对方 ID 时可主动打开并查询。好友申请、服务端好友关系与群聊都未在本单元实现。
