# 阶段五单元 11：让 Qt 客户端真正收发文本消息

日期：2026 年 11 月 9 日。状态：客户端构建、真实服务联调与窗口截图检查完成，待用户验收。

2026 年 11 月 10 日补充：用户要求按 QQ 风格集中重做 UI，并提前准备后续功能入口。本文保留单元 11 首版的设计与验证过程；当前界面已改为浅色三栏、独立气泡、联系人、群聊和设置页面，原来的内嵌接收方输入与 `QTextBrowser` 展示已替换。当前功能、组件职责、接入接口和实际验证见[客户端说明](../../../client/UUchat/README.md)，后续以该说明及实际源码为准。

本单元的目标是：打开 2 个客户端，登录不同账号，输入对方用户 ID 后双向发送文本，发送方看到保存结果，接收方看到消息。客户端由 AI 维护，阅读时重点理解消息怎样从按钮走到既有服务端，再怎样返回界面，以及界面状态与服务端状态的区别。

## 1. 原来的缺口，以及本次架构变化

单元 10 已经在服务端实现“先保存，再向接收方的在线连接推送”。但原客户端认证成功后仍在登录页自动做一次回显；`MainWindow` 虽然有源码，却没有加入可执行目标，窗口内容也是空的。`ChatConnection::handle_frame()` 只认识认证与回显，收到真实消息通知 `2023` 会落入协议失败分支并断开。

本次先补消息数据和协议接口，再建立聊天页与主窗口，最后把认证成功的入口接过去：

```text
LoginDialog：HTTP 登录、TCP 认证流程、窗口切换
  ├─ 拥有 ChatConnection
  │    └─ 拥有 QTcpSocket：连接、ILV 收发、业务响应解释
  └─ 拥有 MainWindow：导航与页面容器
       └─ 拥有 ChatPage：会话列表、消息数据、草稿、输入与展示
            └─ 借用 ChatConnection，通过信号接收结果
```

`MainWindow` 是带 `Qt::Window` 标志的独立窗口，虽然受登录窗口的对象生命周期管理，显示时仍是单独的聊天主窗口。隐藏登录窗口不会销毁连接。

客户端仍只有 Qt UI 线程：按钮回调、HTTP 结果、socket 信号与页面更新都在同一事件循环中执行。界面等待网络时不会阻塞，也没有新增线程、互斥锁或 Asio strand。服务端的 Session、Server strand、逻辑线程、MySQL 和协议契约均保持不变。

## 2. 先让消息成为数据，而不是一段控件文字

新增 [chatmessage.h](../../../client/UUchat/chatmessage.h)，定义客户端拥有的消息记录：

```cpp
struct ChatMessage
{
    enum class Status { Saved, Received };
    qint64 id = 0;
    qint64 sender_id = 0;
    qint64 recipient_id = 0;
    QString text;
    Status status = Status::Saved;
};
```

`id` 是 MySQL 分配的消息 ID，与 Session UUID 无关。`sender_id` 与 `recipient_id` 是稳定用户 ID；正文由 `QString` 持有，不引用 socket 接收缓冲。`Saved` 表示本连接收到服务器保存确认，`Received` 表示本连接收到推送。两者都没有表达“对方已读”。

这一步使协议层可以交付完整数据，界面也能在切换会话时重新生成展示，而不是从文本框里反向解析消息。当前没有提前加入群 ID、文件对象或抽象消息基类。

## 3. 给连接对象补齐发送、保存确认与推送

### 3.1 接口先解决“响应属于哪条消息”

[chatconnection.h](../../../client/UUchat/chatconnection.h) 新增：

```cpp
bool send_message(qint64 recipient_id, const QString& text);
void message_saved(const ChatMessage& message);
void message_received(const ChatMessage& message);
void message_rejected(const QString& reason);
std::optional<ChatMessage> pending_message_;
```

前三个信号分别把保存成功、接收消息和发送拒绝交给界面。网络失败仍使用原来的 `failed()`，连接结束仍使用 `disconnected()`。界面因此能区分“这条消息被拒绝”和“连接已经不可用”。

必须保留 `pending_message_` 的原因来自当前协议：

```json
{"error":0,"msg":"saved","message_id":42}
```

`2022` 没有接收方、正文或请求序号。客户端一次只等待一条发送结果，就能把 `message_id` 补到唯一在途消息上。这里没有扩展服务端协议；等待期间暂时禁用发送、编辑与会话切换，收到结果后恢复。

### 3.2 send_message()：先记住上下文，再写入 Qt 缓冲

查看 [chatconnection.cpp](../../../client/UUchat/chatconnection.cpp)：

```cpp
pending_message_ = ChatMessage{0, user_id_, recipient_id, text,
                               ChatMessage::Status::Saved};
return send_frame(kSendMessageRequest,
                  QJsonObject{{"recipient_id", recipient_id}, {"text", text}});
```

函数先确认已经认证且没有在途消息，再检查正用户 ID 与非空正文。检查只用 `trimmed()` 判断是否全为空白，真正发送的正文保留原始换行与空格。

随后保存本次发送方、接收方和正文。此时 ID 为 `0`，记录只在连接对象内部，尚未出现在消息列表；结构中的状态默认值也不代表已收到保存确认。

JSON 请求只包含接收方与正文。发送方由服务端 Session 的认证身份决定，客户端没有新增可伪造的 `sender_id` 请求字段。

原来的 `send_frame()` 改为返回 `bool`。它仍把紧凑 JSON 编成大端序 ILV 帧，交给 `QTcpSocket::write()`；返回 `true` 只表示已交给 Qt 发送缓冲，不能据此显示保存成功。

帧体超过 1024 字节时，聊天发送清除 `pending_message_` 并发出 `message_rejected()`，保留连接。真正的 socket 写入失败仍走原来的 `fail()`，清理连接后通知界面。认证请求与回显接口继续保留。

### 3.3 handle_frame()：三类业务结果各走自己的路径

原来的 `read_frames()` 继续处理半帧和连续多帧，再把完整 JSON 交给 `handle_frame()`。本次增加的编号为 `2021`、`2022`、`2023`，与服务端现有契约一致。

收到 `2022` 时，函数检查认证状态、成功码、在途记录与正消息 ID，然后：

```cpp
auto message = *pending_message_;
message.id = response.value("message_id").toInteger();
pending_message_.reset();
emit message_saved(message);
```

局部 `message` 拥有自己的数据；先清除在途状态，再通知页面，因此页面处理结果后可以继续发送。只有执行到这里，页面才得到一条 `Saved` 消息。

收到 `2023` 时，从通知中取出消息 ID、发送方与正文，再把当前认证用户作为接收方，构造 `Received` 消息并发出 `message_received()`。**推送没有 `error` 字段**，所以这一路不要求 `error == 0`，也不要求本连接正在等待发送响应。接收消息与自己发送消息是两条独立路径。

收到 `2099` 时，如果 `request_id == 2021` 且确有在途发送，就清除在途记录并发出 `message_rejected()`。接收方不存在、正文过长、存储暂不可用分别显示对应原因，其他发送拒绝保留服务器说明；这些分支均不关闭已认证连接。原有认证与协议失败路径继续使用 `fail()`。

最后，`reset()` 配套清除 `pending_message_`。连接断开后不能让上一条发送上下文被下一次登录复用；断开时也不能擅自判断上一条消息究竟有没有落库。

## 4. 有了业务接口，再建立可切换的聊天页面

### 4.1 ChatPage 的构造顺序与数据归属

新增 [chatpage.h](../../../client/UUchat/chatpage.h) 和 [chatpage.cpp](../../../client/UUchat/chatpage.cpp)。构造函数按 3 步建立页面：

1. 建立左侧接收方 ID 输入框、“开始聊天”按钮与会话列表。
2. 建立右侧会话标题、消息展示区、正文编辑区、结果提示与发送按钮，用 `QSplitter` 连接两侧。
3. 连接用户操作与 `ChatConnection` 的业务信号，初始化空白展示和按钮状态。

控件由 Qt 父子关系拥有；`connection_` 只是借用指针，页面不创建第二条 TCP 连接。所有 `connect()` 都指定页面作为接收上下文，页面销毁时连接自动解除。

页面中的真实数据为：

```cpp
struct Conversation {
    QVector<ChatMessage> messages;
    QString draft;
};
QHash<qint64, Conversation> conversations_;
qint64 current_peer_ = 0;
```

当前私聊用对方用户 ID 作为会话键，`current_peer_` 表示正在查看谁。每条会话记录分别保存消息与草稿；列表项只在 `Qt::UserRole` 中保存这个键，不拥有另一份消息集合。

### 4.2 打开和切换会话怎样改变状态

“开始聊天”调用 `open_conversation()`，通过 `toLongLong(&valid)` 解析正 int64 用户 ID，避免把服务端 ID 缩小为普通 `int`。格式正确只表示能创建一个本地会话项，不证明该账号存在；存在性由发送时的服务端查询判断。

`ensure_conversation()` 先扫描已有列表项，找到就复用，否则建立一个保存用户 ID 的新项。当前会话数量很少，没有为控件再增加一份哈希索引。

`setCurrentItem()` 引发 `select_conversation()`：先把编辑框正文保存到旧会话草稿，再更新 `current_peer_`，恢复新会话的草稿，最后刷新消息和按钮。切换会话不会重新认证，也不会更换 TCP 连接。

### 4.3 点击发送后，页面为什么先进入等待状态

发送按钮调用 `send_current_message()`：

```cpp
sending_ = true;
feedback_->setText(tr("正在等待服务器保存结果…"));
update_controls();
if (!connection_->send_message(current_peer_, composer_->toPlainText())) {
    sending_ = false;
    update_controls();
}
```

先设置等待状态再调用连接接口，是因为本地长度检查可能同步发出拒绝信号；顺序颠倒会把已经处理完的失败重新覆盖成“等待中”。正文此时仍保留在编辑框里，尚未清空。

`update_controls()` 统一读取连接状态、当前会话、`sending_` 和正文。只有已连接、已选会话、没有在途发送且正文不全为空白时才能发送。等待保存结果期间，正文与目标均不可修改。

收到 `message_saved()` 后，构造函数中连接的回调先结束等待，再归档消息、清空编辑框，显示消息 ID 与“已保存，尚无送达确认”，然后恢复操作。收到 `message_rejected()` 则只结束等待和显示原因，不清正文。

### 4.4 收到消息后怎样找到正确会话

`message_received()` 的页面回调调用 `append_message()`。对于保存成功的发送消息，对方是 `recipient_id`；对于接收的通知，对方是 `sender_id`。因此，即使新消息来自当前没有打开的用户，也能归入自己的会话。

`append_message()` 在该会话中按消息 ID 查找，首次出现时追加；同一账号给自己发送消息时，保存确认和推送可能对应同一个 ID，已有记录会合并，保存确认保留 `Saved` 状态。这里没有把正文相同误判为同一条消息。

若当前没有选中会话，就选中来信会话；若正在查看它，就刷新正文，否则只在对应列表项显示“新消息”，不抢走用户正在编辑的会话。

`render_conversation()` 读取消息数据生成当前展示，自己的消息靠右、来信靠左，并显示消息 ID 与状态。正文先调用 `toHtmlEscaped()`，再把换行转换成展示用的 `<br>`，所以输入 `<b>文本</b>` 时仍显示这些原始字符。`QTextBrowser` 也关闭了链接跳转。重新选中会话时移除本地“新消息”提示，这只是界面提示，不向服务器写入已读状态。

## 5. 主窗口承担页面编排，再接回登录入口

### 5.1 MainWindow 的布局与生命周期

[mainwindow.ui](../../../client/UUchat/mainwindow.ui) 从空窗口变成导航与内容两部分：左侧显示品牌、当前用户 ID、消息入口、连接状态和返回登录按钮；右侧是 `QStackedWidget pages`。沿用登录界面的深色和蓝色风格，窗口有最小尺寸，会话区与聊天区可以拖动调整宽度。

[mainwindow.h](../../../client/UUchat/mainwindow.h) 的构造函数改为接收 `ChatConnection*`，声明 `show_for_user()`、`logout_requested()` 和关闭事件处理。[mainwindow.cpp](../../../client/UUchat/mainwindow.cpp) 创建 `ChatPage` 并放进 `pages`，消息按钮负责选中该页面；窗口本身不拼 JSON，也不保存正文。

`show_for_user(user_id)` 先更新账号和连接标签，再调用 `ChatPage::begin_session()`，最后显示主窗口。`begin_session()` 清空旧会话、旧草稿、列表与输入框，设置本次身份和已连接状态。登录后展示的是本次会话数据，不是自动恢复的数据库历史。

连接失败或结束时，主窗口更新状态并调用 `set_connected(false)`。页面保留已有消息与正文，禁用发送；若断开前正在等结果，就明确提示“上一条发送结果未知”，不会把它显示成保存失败或保存成功。

点击返回登录会发出 `logout_requested()`。关闭主窗口也发出同一信号并接受关闭事件，让登录窗口先显示，再完成聊天窗口关闭；同时避免拦截应用的整体退出。析构函数继续释放 Designer 的 `ui` 包装，子控件由 Qt 对象树释放。

### 5.2 LoginDialog 从“回显验收”切换到“进入聊天”

[logindialog.h](../../../client/UUchat/logindialog.h) 增加 `MainWindow* main_window_`。构造时先创建 `chat_`，再用它创建主窗口，两者均由登录窗口管理。

[logindialog.cpp](../../../client/UUchat/logindialog.cpp) 的 HTTP 登录、Token 传递与认证检查没有改变。变化发生在 `authenticated()` 回调：

```cpp
set_busy(false);
ui->labelStatus->setText(tr("已认证，用户 ID：%1。").arg(user_id));
main_window_->show_for_user(user_id);
hide();
```

原来的自动回显与回显结果展示被替换为显示聊天主窗口。`send_echo()` 本身继续保留，但不再作为登录后必须执行的业务。

登录窗口收到 `logout_requested()` 后主动断开本条 TCP 连接，隐藏主窗口，再显示登录页。登录页自身关闭时，析构函数先显式删除借用连接的主窗口，随后再由 QObject 销毁 `ChatConnection`，保证页面不会活到其借用对象之后。

最后，[CMakeLists.txt](../../../client/UUchat/CMakeLists.txt) 把 `chatmessage.h`、`chatpage.h/.cpp` 和之前没有编译的 `mainwindow.h/.cpp/.ui` 加入 `UUchat` 目标，让 Qt 的 MOC/UIC 与链接步骤真正包含这套界面。`main.cpp` 仍从登录窗口启动。

## 6. 串起一次完整互聊

```text
A 点击登录
  → HTTP /login 获取凭据
  → ChatConnection 建连并发送 2011
  → 收到 2012，切换到 MainWindow / ChatPage

A 选择 B 的用户 ID，点击发送
  → ChatPage 标记等待，保留正文
  → ChatConnection 保存唯一在途消息并发送 2021
  → A 的 Session strand 解帧，投递到逻辑线程
  → MessageDispatcher 调用 MessageStore 保存到 MySQL
  → 保存成功，构造 2022 与接收方的 2023
      ├─ A 的 Session strand / 发送队列 → A 收到 2022
      │    → 补齐消息 ID → message_saved → 展示“已保存”、清正文
      └─ Server strand 查 B 的全部在线 Session
           → 各自 strand / 发送队列 → B 收到 2023
           → message_received → 归入 A 对应会话并展示
```

两端收到结果的先后不作保证：不能因为 A 已看到保存确认，就推断 B 已处理通知；也不能要求 B 必须等 A 的界面更新后才显示来信。

## 7. 扩展位置与本单元边界

搜索可以接入 `ChatPage` 的会话列表区域；设置、联系人等页面可以加入主窗口的 `pages`。消息记录与显示控件分开后，历史读取可以把结果归入已有会话，而不必从展示文本重建数据。

群聊仍需要新增服务端群成员关系、路由与存储契约，再把当前的私聊用户 ID 键扩展为能区分会话类型的标识。本单元保留这些修改的位置，没有把当前私聊协议包装成已经支持群聊，也没有提前添加空的群聊、搜索和设置按钮。

当前界面仅展示本次登录期间收到推送或取得保存确认的消息；退出登录后清空这些内存数据。MySQL 中已经保存的记录仍然存在，但 Qt 尚未发送 `2031` 查询，不会自动补读离线消息，也没有持久化游标、自动重连、送达确认或已读状态。一次等待一个发送结果是当前协议下的明确限制。

## 8. 构建、使用与实际验证

客户端沿用本机 Qt 6.11.0 Kit；它使用 MinGW，仅构建 Qt 客户端。GateServer、ChatServer 仍使用已有 MSVC 版本，本单元没有修改或重建服务端。

在项目根目录构建并启动客户端：

```powershell
$env:Path = 'D:\Qt\Tools\mingw1310_64\bin;D:\Qt\6.11.0\mingw_64\bin;' + $env:Path
cmake --build .work/client-build --parallel 4
Start-Process -FilePath .work/client-build/UUchat.exe
Start-Process -FilePath .work/client-build/UUchat.exe
```

先保持 Redis 运行，再按[单元 6](unit-06-mysql-foundation.md)启动已有 MySQL 实例。GateServer 与 ChatServer 都需要应用数据库密码；在各自 PowerShell 终端加载本地密码后，分别启动对应服务：

```powershell
$credentials = Get-Content .work/mysql-dev/credentials.json | ConvertFrom-Json
$env:UUCHAT_MYSQL_PASSWORD = $credentials.app_password

# 一个终端运行：
& .work/build/GateServer-mysql-msvc/Release/GateServer.exe 8080
# 另一个终端加载相同环境变量后运行：
& .work/build/ChatServer-mysql-msvc/Release/ChatServer.exe 14514
```

客户端继续从可执行文件旁的 `config.ini` 读取 HTTP 和 TCP 地址。登录两个不同账号后，从左侧查看各自的用户 ID，在对方窗口输入该 ID 并开始聊天即可。消息编辑区的 Enter 用于换行，点击发送按钮提交；返回登录或关闭聊天主窗口均回到登录页。

本机客户端构建成功；两个独立进程中的实际 Qt 窗口在 offscreen 模式连接真实 MSVC GateServer、ChatServer、Redis 和 MySQL，完成登录认证与中文双向收发。发送确认和推送的消息 ID 一致，换行与 HTML 字符作为普通正文展示，3 条成功消息实际持久化。接收方不存在与本地超长正文后，连接与正文保留，修改后继续发送成功；会话草稿切换可恢复，关闭聊天窗口返回登录，重新登录清空上次内存数据，服务端断开后禁止发送。窗口截图已检查。

临时账号、消息与 Token 已清理，测试启动的服务正常退出。以上验证只覆盖本单元客户端核心流程，不代表 Qt 已接入离线查询或整个阶段五已经验收。
