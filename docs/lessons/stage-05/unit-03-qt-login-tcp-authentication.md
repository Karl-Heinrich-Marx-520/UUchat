# 阶段五单元 3：客户端怎样从 HTTP 登录走到 TCP 认证

日期：2026 年 11 月 7 日。状态：客户端构建和核心流程验证完成，待用户验收。

本单元解决上一单元留下的客户端缺口：用户点击登录后，Qt 自动请求 GateServer 获取凭据，再连接 ChatServer 完成身份认证。最终仍停在登录页显示认证结果，并通过已有回显确认收发；不增加聊天主界面和用户间消息转发。

## 1. 先理解“切换”的含义

GateServer 和 ChatServer 始终是两个独立进程。GateServer 不把自己的 HTTP socket 转交给 ChatServer，也不会因为账号注册成功就创建聊天连接。客户端必须先获取登录凭据，再新建 TCP 连接，把凭据带过去。

```text
点击登录
  → Httpmgr 发送 POST /login
  → GateServer 返回 user_id/token
  → LoginDialog 调用 ChatConnection::start()
  → QTcpSocket 建立另一条 TCP 连接
  → connected 回调发送 2011 认证帧
  → ChatServer 校验 Redis 凭据并绑定 Session 身份
  → 客户端收到 2012，才显示“已认证”
  → 自动发送一次 2001 回显，收到 2002 后显示验证结果
```

注册仍然只是创建账号，成功后返回登录页；本单元没有把注册与登录合并。服务器的密码验证、Token 签发、Redis 校验和 Session 身份绑定全部沿用单元 2，本次只补齐客户端的执行顺序。

## 2. 对象怎样协作

| 对象 | 本单元的职责 | 所有权 |
|---|---|---|
| `LoginDialog` | 读取账号密码、发起登录、显示进度和错误 | 应用主函数创建窗口 |
| 现有 `Httpmgr` | 异步发送 HTTP 请求，将登录响应交给登录页 | 沿用进程级单例 |
| 新增 `ChatConnection` | TCP 建连、ILV 收发、判断认证响应 | 由 LoginDialog 的 QObject 父子关系拥有 |
| `QTcpSocket` | Qt 事件循环中的网络读写及发送缓冲 | 由 ChatConnection 的 QObject 父子关系拥有 |

`ChatConnection` 没有照搬参考教程中的 TCP 单例和 `shared_from_this()`。当前一份客户端只需要一条聊天连接，让登录窗口拥有它，就能清楚表达连接何时创建、何时随窗口销毁。所有回调都带 `this` 作为接收上下文，Qt 在接收对象销毁时自动断开连接。

本单元没有创建新的网络线程。HTTP 请求、socket 信号和界面更新都由 Qt 事件循环推进；等待网络期间不调用 `waitForConnected()` 或其他阻塞等待，因此界面仍能处理绘制和窗口事件。服务端的 Asio 线程池、strand 和业务队列没有变化。

## 3. 沿源码读一次登录

### 3.1 登录按钮只负责启动 HTTP 请求

从 [logindialog.cpp](../../../client/UUchat/logindialog.cpp) 的 `on_btnLogin_clicked()` 开始。函数检查本地账号密码格式后，执行：

```cpp
set_busy(true);
ui->labelStatus->setText(tr("正在通过 HTTP 登录…"));
Httpmgr::GetInstance().PostHttpReq("/login",
    QJsonObject{{"username", user}, {"password", pass}},
    ReqId::ID_LOGIN_USER, Modules::LOGINMOD);
```

`set_busy(true)` 禁用登录、注册和输入框，防止同一次操作尚未结束又提交请求。它只表示“正在等待异步步骤”，不表示用户已经通过认证。`PostHttpReq()` 提交请求后立即返回，后续流程由响应信号继续。

[global.h](../../../client/UUchat/global.h) 新增 `ID_LOGIN_USER` 和 `LOGINMOD`，分别标识这次 HTTP 请求和它所属的界面模块。这些编号只供客户端分发 HTTP 结果使用，不能拿来代替 TCP 的 `2011/2012` 消息编号。

### 3.2 Httpmgr 把登录响应交回登录页

查看 [httpmgr.cpp](../../../client/UUchat/httpmgr.cpp)。HTTP 请求仍使用原有 `QNetworkAccessManager`；本次为登录设置了 5 秒传输超时，并增加登录模块分发：

```cpp
} else if (mod == Modules::LOGINMOD) {
    emit sig_login_mod_finish(id, res, err);
}
```

原来保留 HTTP 错误响应体的逻辑继续使用。因此，密码错误的 HTTP `401` 仍能把 JSON 业务码交给界面解释，不会一律变成“无法连接网关”。

`LoginDialog` 构造时把这个信号连接到 `slot_login_mod_finish()`。该函数区分网络失败、非法响应和业务拒绝；这些分支恢复输入并显示原因。成功后提取用户 ID 和 Token，再执行：

```cpp
ui->lineEditPassword->clear();
ui->labelStatus->setText(tr("HTTP 登录成功，正在连接 ChatServer…"));
chat_->start(user_id, token);
```

此时密码校验已经通过，客户端取得了登录凭据，但还没有 TCP 认证结果。密码从输入框清除；用户 ID 和 Token 传给连接对象，供下一步使用。

### 3.3 ChatConnection 保存本次凭据，再异步建连

打开 [chatconnection.cpp](../../../client/UUchat/chatconnection.cpp)，查看 `start()`：

```cpp
reset();
user_id_ = user_id;
token_ = token;
state_ = State::Connecting;
socket_->connectToHost(host_, port_);
```

`reset()` 清除旧连接状态。后面两次赋值保存本次凭据，使 HTTP 回调返回、局部变量销毁后，异步建连回调仍能使用它们。`connectToHost()` 只开始连接，不代表连接已经成功。

地址由构造函数从可执行文件旁的 `config.ini` 读取，当前默认是 `127.0.0.1:14514`。只有单个 ChatServer，所以本单元先采用客户端配置，不增加网关调度、StatusServer 或地址选择逻辑。

### 3.4 TCP connected 只推动到“正在认证”

同一文件的构造函数连接了 socket 信号：

```cpp
connect(socket_, &QTcpSocket::connected, this, [this] {
    state_ = State::Authenticating;
    emit authenticating();
    send_frame(kAuthenticateRequest,
               QJsonObject{{"user_id", user_id_}, {"token", token_}});
});
```

TCP 握手完成后，客户端才发送 `2011`。`authenticating()` 让界面显示“TCP 已连接，正在认证用户身份”，不会提前显示登录完成。服务端收到这帧后，仍执行单元 2 的 Redis 校验和 Session strand 身份应用。

`send_frame()` 把 JSON 转成 UTF-8 字节，写入大端序的 2 字节消息 ID 和 2 字节正文长度，再交给 `QTcpSocket::write()`。Qt 管理待发送字节，本类不保存指向局部帧对象的裸指针，也不照搬 Asio Session 的手写发送队列。

### 3.5 收到认证成功响应才改变客户端状态

`readyRead` 信号调用 `read_frames()`。该函数把可读字节追加到 `receive_buffer_`，先检查 4 字节帧头，再等待完整正文：半帧保留，完整帧移出，剩余数据继续循环处理。这与服务端的 ILV 边界一致，但使用 Qt 的 QByteArray，不修改或链接服务端解码器。

完整 JSON 交给 `handle_frame()`，认证成功分支为：

```cpp
if (state_ == State::Authenticating && id == kAuthenticateResponse
    && error == 0 && response.value("user_id").toInteger() == user_id_) {
    state_ = State::Authenticated;
    token_.clear();
    emit authenticated(user_id_);
    return;
}
```

这里同时检查阶段、响应类型、业务结果和用户 ID。**只有这段代码执行，客户端才进入已认证状态。** Token 在本地清除，用户 ID 继续标识这条连接的身份；这不会删除 Redis 中的 Token 或改变其 TTL。

窗口收到 `authenticated()` 后显示用户 ID、把按钮改为“断开连接”，并自动调用 `send_echo()`。服务端按已认证业务处理回显；客户端收到 `2002` 后，把回显文本显示在状态区。这里验证的是本条连接，不是向另一个用户发送聊天消息。

## 4. 三种成功分别意味着什么

| 事件 | 已经证明的事情 | 下一步 |
|---|---|---|
| HTTP 登录成功 | GateServer 接受账号密码，已签发凭据 | 建立 TCP 连接 |
| TCP 连接成功 | 客户端已连接 ChatServer 监听端口 | 发送认证帧 |
| TCP 认证成功 | ChatServer 已接受凭据并绑定 Session 身份 | 允许普通业务 |

这三个步骤不能相互替代。例如 HTTP 已成功、ChatServer 却没有启动时，界面显示 TCP 连接失败并恢复登录操作；不能因为拿到了 Token 就显示已认证。

网络错误、非法 ILV 或服务端拒绝都进入 `fail()`：先 `reset()` 关闭连接、清除身份，再通知界面。`reset()` 在 `abort()` 前设置 Disconnected，避免 Qt 同步触发断开信号时重复覆盖失败原因。主动点击“断开连接”也清理本条连接，之后可以换账号重新登录。

## 5. 使用方式和本单元边界

服务端继续使用已有 MSVC Release 版本。客户端沿用现有 Qt 6.11.0 Kit；该 Kit 使用 MinGW，仅用于 Qt，不用于 GateServer 或 ChatServer。

在项目根目录构建客户端：

```powershell
$env:Path = 'D:\Qt\Tools\mingw1310_64\bin;D:\Qt\6.11.0\mingw_64\bin;' + $env:Path
cmake --build .work/client-build --parallel 4
```

确认 Redis 正常运行，在两个终端分别启动服务，然后启动客户端：

```powershell
# 终端 1
& .\.work\build\GateServer\Release\GateServer.exe 8080
# 终端 2
& .\.work\build\ChatServerProtocol-msvc\Release\ChatServer.exe 14514
# 客户端
& .\.work\client-build\UUchat.exe
```

配置中的两组地址各有用途：

```ini
[GateServer]
host = localhost
port = 8080

[ChatServer]
host = 127.0.0.1
port = 14514
```

构建会将源码中的 `config.ini` 复制到客户端可执行文件旁。运行时读取的是可执行文件旁这份配置；临时改它可以直接重启客户端生效，重新构建则会再次按源码配置复制。

使用时先注册账号，回到登录页输入账号密码，观察状态区依次显示 HTTP 登录、TCP 认证和回显结果。已认证后账号输入被锁定，点击“断开连接”恢复；当前没有进入聊天主界面。

本机已完成客户端构建，并用实际 Qt 窗口在 offscreen 模式连接 MSVC 服务端，验证不同用户登录认证、错密码重试、主动断开以及 ChatServer 不可连接时恢复操作；ILV 半帧和连续多帧接收也已通过。认证后的界面截图已检查，状态文字可读。本次没有修改服务端源码或重跑服务端构建。

账号仍在网关内存中；重置账号时同时重启 ChatServer。当前不做自动重连，也没有增加 TCP 建连和认证阶段的应用层超时；HTTP 登录有 5 秒传输超时，TCP 网络错误由 Qt 通知。用户间消息转发、在线用户索引和聊天界面留到后续单元。
