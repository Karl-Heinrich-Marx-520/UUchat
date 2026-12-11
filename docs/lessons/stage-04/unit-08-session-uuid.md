# 阶段 4 单元 8：用字符串 UUID 管理 Session

日期：2026 年 10 月 27 日；同日补充 UUID 生成器复用。分支：`stage/04-chatserver-protocol`。开始时提交为 `3d5340b`，工作区干净。

本单元目标是让每条 TCP 连接拥有一个稳定、只读的字符串 ID，并让 Server 使用该 ID 登记、注销和记录 Session。本单元不改 ILV 帧、JSON 消息或客户端协议。

## 当前状态与方案选择

单元开始前检查了根目录 `AGENTS.md`、阶段三出口记录、单元 7 教学文档、当前 ChatServer 源码以及 Asio 学习笔记和 `参考/llfcchat/server/ChatServer/`。当时 `sessions_` 已是 `std::unordered_map<Session*, std::shared_ptr<Session>>`：Server 以对象地址作为键，映射值持有 Session；注销接口仍接收 `shared_ptr`，再用 `session.get()` 查找。旧代码只完成了前一个改动，尚未引入连接 ID。

参考代码和 Asio 笔记使用 Boost.UUID 的 `random_generator`，因此本单元沿用该做法，但只借鉴 ID 生成和登记关系，采用 UUchat 当前的 C++20 写法。UUID 和雪花算法不是同一种算法：UUID v4 使用随机数据生成 128 位标识；常见雪花算法组合时间、节点编号和序列号，生成 64 位整数。当前服务不需要按 ID 时间排序或跨节点递增，因此用现有 Boost.UUID 生成 UUID v4，再转成字符串，不额外引入节点编号、时钟和序列号状态。

UUID v4 碰撞概率极低，但随机 ID 并非数学上绝对不重复。Session ID 只标识一次 TCP 连接，不是用户 ID，也不承担 Token 身份验证。

本单元的验收目标是：MSVC 构建通过；多条连接拥有格式正确、彼此不同的 UUID v4；同一连接多次收发时 ID 不变；正常断连、非法协议和服务器主动关闭都能注销对应 ID；现有回显仍能工作。

## 对象关系和执行顺序

```text
Server
  session_id_generator_（随 Server 初始化，accept 时复用）
  sessions_
    std::string 键（Session ID 副本）
        -> std::shared_ptr<Session> 值（保持对象存活）
             -> const std::string id_（Session 自身保存的稳定 ID）
             -> socket、decoder、发送队列及连接状态
```

键用于查找连接，映射值和异步回调中的 `shared_ptr` 负责对象生命周期。ID 不代替 `shared_ptr`，也不改变现有“一个 Session 对应一条 socket”的模型。运行顺序是：accept 完成 → Server 生成 ID → 构造 Session 并接收 ID → Server 按 ID 登记 → `start()` 发起读取 → 正常 EOF 或协议错误时按 ID 注销；服务器主动停止也会让读回调走同一注销路径。

## 代码变化

`server/ChatServer/include/Session.h` 加入 `<string>`，新增只读接口 `const std::string& id() const noexcept`，并将 `const std::string id_` 作为 Session 成员。`const` 使 ID 初始化后不可修改；接口返回常量引用，避免读取 ID 时复制字符串。该引用只在 Session 存活期间有效。

生成器复用调整涉及下面 4 处代码，按执行顺序阅读：

1. `server/ChatServer/include/Server.h` 包含 `<boost/uuid/random_generator.hpp>`，声明 `boost::uuids::random_generator session_id_generator_`。这个成员随 Server 默认构造一次，初始化随机数状态；它活到 Server 销毁，不为每条连接重新构造。调用生成器会推进内部状态，从而产生后续 UUID。当前只由唯一 I/O 线程的 accept 回调访问，不需要额外加锁。
2. `server/ChatServer/src/Server.cpp` 包含 `<boost/uuid/uuid_io.hpp>`。accept 成功后执行 `auto id = boost::uuids::to_string(session_id_generator_());`：调用已有生成器产生 UUID，再转成当前连接独立拥有的字符串。这一步每条连接执行一次，生成器对象本身继续保留。
3. 同一回调调用 `std::make_shared<Session>(std::move(socket), *this, logic_pool_, std::move(id))`，把 socket 和 ID 传给新 Session。`std::move(id)` 允许把字符串资源转交给构造参数；回调中的局部 `id` 随后不再使用。`Session.h` 的构造声明相应增加按值参数 `std::string id`，表示 Session 接收并保存这个值，而不是保存外部引用。
4. `server/ChatServer/src/Session.cpp` 不再包含 Boost.UUID 头文件，初始化列表改为 `id_(std::move(id))`，把参数移入只读成员。目标成员是 `const` 不妨碍构造时从非 const 参数移动初始化，只限制构造完成后的修改。此后 Session 只保存 ID，不参与随机数生成；返回 ID 的接口注释也改为“构造时接收”。

关键代码对应如下：

```cpp
// Server 成员，默认构造一次。
boost::uuids::random_generator session_id_generator_;

// accept 成功回调：复用生成器，将结果移交给 Session。
auto id = boost::uuids::to_string(session_id_generator_());
auto session = std::make_shared<Session>(
    std::move(socket), *this, logic_pool_, std::move(id));

// Session 构造函数的初始化列表中：
id_(std::move(id))
```

最初的 `boost::uuids::random_generator()()` 写法会为每条连接构造临时生成器、初始化随机状态、生成一个 UUID 后销毁。现在只保留每条连接必须完成的生成和字符串化步骤；没有运行性能基准，不能将这次调整表述为已测得吞吐或延迟改善。本次使用的 Boost.UUID 接口通过项目现有 Boost 1.91.0 头文件即可构建，不需要修改 CMake 或新增链接库。

`server/ChatServer/include/Server.h` 的容器为 `std::unordered_map<std::string, std::shared_ptr<Session>>`。Session 构造完成后，accept 回调继续执行 `sessions_.emplace(session->id(), session)`，再调用 `session->start()`。`emplace` 将 ID 字符串复制到映射键，将 `shared_ptr` 放入值；先登记再启动读取，保证连接从开始收数据时就已属于 Server。关闭遍历继续访问每个映射值的 `shared_ptr`，因此 `Server::stop()` 无需改变所有权方式。

Server 的注销接口从 `remove_session(shared_ptr<Session>)` 改为 `remove_session(const std::string&)`。`Session::handle_read()` 的两个终止分支——非法帧处理和读结束/停止处理——均先执行 `stop()`，再调用 `server_.remove_session(id_)`。Server 以 `sessions_.erase(id)` 删除对应键。发起注销的读回调仍捕获 `self`，因此移除 map 的强引用后，Session 至少会活到该回调结束；其他尚未结束的异步操作也可能继续持有它。注销和析构是两个不同的时刻。

最后，Session 的创建、收包、业务投递、回包、停止、注销及析构日志都增加 `session_id`；Server 的登记和注销日志也记录 ID 与 active 数量。`main.cpp` 的启动提示说明当前使用 UUID v4。协议里的 `id=2001` 仍表示消息类型，`session_id` 才表示 TCP 连接，二者含义不同。Session 注释也相应改为按 ID 从会话表注销。

## 初次引入字符串 ID 的验证

实际使用已有的 Visual Studio 18 2026 CMake/MSVC 构建目录运行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
```

构建通过。随后运行 `python -B .work/stage04-unit08/verify.py`，使用本轮临时脚本在临时端口 `49727` 运行有界 TCP 验收，验证同一连接上的 ID 稳定、3 条连接拥有不同的 UUID v4、4 个 echo 响应正常，以及 EOF、非法消息编号和 Ctrl+C 三条终止路径都注销各自 ID。日志中创建、登记、注销、析构各 3 次，各阶段的 ID 集合一致；服务器退出码为 0，没有 Fatal、读失败或写失败日志。该脚本和运行日志保留在本机 `.work`，没有提交到仓库。

未运行与本单元无关的 Qt、GateServer、Redis/gRPC、压力或性能测试；未引入雪花算法、Token 验证、strand 或多线程 I/O。

## 复用生成器后的验证（2026 年 10 月 27 日）

这次调整开始时提交为 `05ddb54`，工作区干净。修改前通过源码确认临时生成器在每次 Session 构造时创建，没有另跑旧版本或做性能测量。修改后实际执行：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --target ChatServer --parallel 4
python -B .work/stage04-unit08-uuid-reuse/verify.py
```

MSVC Release 构建通过。复用单元 8 的有界 TCP 验收脚本，将副本和新日志放在 `.work/stage04-unit08-uuid-reuse/`，保留初次验收证据。服务器使用临时端口 `51202`，3 条连接生成不同 UUID v4，同一连接重复请求时 ID 不变，4 个 JSON 回显均正确；EOF、非法消息编号和 Ctrl+C 都按各自 ID 注销。创建、登记、注销、析构各 3 次，各阶段 ID 集合一致；进程退出码 0，无 Fatal、读失败或写失败。结果保存在该目录的 `result.json`，本轮没有扩展其他模块测试。

## 复述本单元

可以按 `Server::accept_next()` 复用生成器 → `Session` 接收 ID → `sessions_.emplace()` → `Session::start()` → `handle_read()` 终止分支 → `remove_session(id_)` 的顺序复述连接登记和注销。关键区别是：ID 回答“这是哪条连接”，map 中的 `shared_ptr` 回答“Server 是否继续持有这个对象”，回调捕获的 `shared_ptr` 则保证异步操作结束前对象仍有效。
