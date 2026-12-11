# 单元 4 补充：解码器尾部直接接收

日期：2026 年 10 月 25 日。分支：`stage/04-chatserver-protocol`。

本次是用户提出的单元 4 局部改进，不开始后续教学单元。改动前 HEAD 为 `a41c401`，工作区干净；已核对项目规则、解码器、Session、现有协议测试与单元 4 的实际网络验收记录。

结论是采用用户建议的 `prepare/commit/try_pop` 接口，把 Session 的独立接收数组移除，让新字节直接写入解码器 vector 的尾部。协议字段、非法帧处置、读回调保活、单线程运行和不回包的行为均不变。

## 为什么不能直接把整个 vector 交给读取

原路径是 `async_read_some(read_buffer_) → decoder_.append(...)`，解码器复制有效字节。若只把数组替换成 `asio::buffer(buffer_)`，接收位置会从 vector 首部开始，而首部可能有上次未收齐的半帧；同时 `capacity()` 中尚未建立的元素不能等同于 vector 的有效可接收范围。

本轮核对 Boost.Asio 官方 `buffer` 和 `basic_stream_socket::async_read_some` 文档：vector 重载依据元素数量构造 buffer，调用者必须保证底层内存有效到完成回调；局部 buffer/span 描述对象的生命周期与底层数据的生命周期是两回事。源码核对路径对应项目使用的 Boost 1.91.0；在线参考为用户提供的以下文档：

- <https://www.boost.org/doc/libs/latest/doc/html/boost_asio/reference/buffer.html>
- <https://www.boost.org/latest/doc/html/boost_asio/reference/basic_stream_socket/async_read_some.html>

因此要分别记录“已确认有效的前缀”和“本次准备接收的尾部”，只把尾部交给 socket，不能覆盖前缀，也不能让尚未收到的尾部参与解析。

## 接口与有效长度如何变化

`server/ChatServer/include/MessageProtocol.h` 将 `append(std::string_view)` 替换为：

```cpp
std::span<char> prepare(std::size_t size);
void commit(std::size_t bytes);
std::optional<Frame> try_pop();
```

实现只增加 `std::optional<std::size_t> prepared_begin_`。空值表示没有准备中的接收区；有值时，它表示准备接收前 vector 的有效长度。这个记录不拥有额外内存，只标记当前接收阶段与尾部起点。

`prepare(size)` 首先用调试断言要求上一轮已提交，再保存当前长度 `begin`，执行 `buffer_.resize(begin + size)`。扩展成功后设置 `prepared_begin_ = begin`，返回 `std::span<char>(buffer_).subspan(begin, size)`。span 指向尾部实际建立的元素，不拥有 vector，也不延长其生命周期。记录在 resize 成功后才设置，扩容失败不会留下一个伪造的准备状态。

`commit(bytes)` 要求已有准备区、且 `bytes` 不超过准备大小，把 vector 收缩到 `*prepared_begin_ + bytes`，随后清除准备状态。未实际写入的尾部不再处于 vector 的有效元素范围；capacity 可能保留，不能把 capacity 当成可解析字节数。

`buffered_bytes()` 在准备期间返回原有效长度，提交后返回当前 vector 长度。因此即使 vector 已为接收临时增大，也不会把未收到的 1024 字节报告为残片。`try_pop()` 用调试断言禁止在准备期间切帧，提交后的校验、消息体复制和前部 erase 沿用原逻辑。

用户给出的 6 字节例子在当前实现中就是：

| 时点 | vector 的 size | prepared_begin_ | buffered_bytes() | 允许操作 |
| --- | --- | --- | --- | --- |
| 已有半帧 | `6` | 空 | `6` | 可 prepare 或尝试取帧 |
| prepare(1024) 后 | `1030` | `6` | `6` | 只让 socket 写 `[6, 1030)`，等待读完成 |
| 完成回调收到 3 字节并 commit(3) | `9` | 空 | `9` | 可调用 try_pop |
| 9 字节刚好构成完整帧并取出 | `0` | 空 | `0` | 可准备下一轮尾部 |

准备大小为调用方提供的合法可分配长度，本轮 Session 固定使用 1024。调试断言用于暴露内部调用顺序错误，Release 的解码器不提供运行时防误用保证；非法网络 ID/长度仍由原来的 `ProtocolError` 处理，不能把内部接口契约与网络输入校验混为一谈。

## Session 如何保证接收地址不失效

`Session.h` 移除 `std::array<char, 1024> read_buffer_` 与 array include，`Session.cpp` 不再创建 string_view 或调用 append。`read_next()` 改成：

```cpp
const auto writable = decoder_.prepare(1024);
socket_.async_read_some(
    boost::asio::buffer(writable.data(), writable.size()),
    [self = shared_from_this()](const boost::system::error_code& error, std::size_t bytes) {
        self->handle_read(error, bytes);
    });
```

`writable` 是局部描述对象，可以在函数返回后销毁；真正被 socket 写入的是 Session 内解码器拥有的 vector。回调仍按值捕获 `self`，所以 Session 和解码器存活到回调执行。用明确的 `data()/size()` 构造 Asio buffer，也不依赖当前 Asio 是否提供 span 专门重载。

`handle_read()` 的第一句必须是 `decoder_.commit(bytes)`，且放在 `if (bytes > 0)` 外。成功收到数据就提交真实长度，再循环取帧；EOF、读错误或主动取消且收到 0 字节时也执行 `commit(0)`，把临时尾部去掉，再记录残片或注销。否则即使没有收到一个字节，resize 建立的接收区也会被误当成数据。

接收过程中不允许再次 prepare、try_pop、扩容、erase、移动或销毁解码器，也不能同时发起第二个读。当前代码靠既有执行顺序保证：`read_next()` 只准备一次；所有切帧都在对应完成回调 commit 之后执行；切完才登记下一轮。只有一个线程运行 io_context。

`Server::stop()` 只关闭 socket，不访问解码器；关闭并不允许立即修改或释放接收内存，仍需等取消完成回调。该回调被 self 保活，进入时 commit(0)，随后注销和释放。若异步操作发起时就抛异常，现有 main 的程序终止边界负责退出，没有增加每层 catch 或恢复流程。

## 改善与代价

这次去掉了“Session 数组 → 解码器 vector”的一次用户态复制，以及每条连接单独持有的接收数组。它没有实现完整零拷贝：`prepare` 的 resize 会建立新元素，可能初始化尾部、触发 vector 扩容并搬移已有内容；`try_pop` 仍复制消息体到 Frame，erase 仍可能移动后续残留字节。

这个取舍让接收内存统一由解码器管理，同时接口多了一个准备/提交契约。本轮没有性能基准，不能由减少一次复制直接推出吞吐或延迟一定改善；暂不增加环形缓冲区、游标压缩或其他优化。

## 测试修改与本轮实际验证

`MessageProtocolTest.cpp` 的既有输入改为测试辅助函数 `receive_bytes`：取 prepare 空间、复制测试数据进去、commit 后再取帧。生产接收路径由 socket 直接写入，该辅助函数只用于构造测试输入。编码和解码实现中的函数及本轮涉及的测试函数都补充了用途与约束注释。

新增两个针对性检查：一个严格复现用户的 `6 → prepare(1024) → commit(3) → 9`，并把多余尾部填入干扰字节，检查取出内容仍为 `hello`、余下有效长度为 0；另一个验证空数据和已有半帧时 commit(0) 都不会制造数据，而且零提交后仍可继续 prepare 并补齐原帧。

原协议测试依赖 `assert`，而 Release 默认定义 NDEBUG，会移除检查；原测试还在 assert 表达式中调用 try_pop，因此关闭断言会连部分状态变化都跳过。本轮在测试翻译单元最前面取消 NDEBUG，让 Release 真正执行所有断言，不改变服务器或协议库 Release 配置。之前记录的“CTest 进程通过”不能替代本轮开启检查后的回归结果。

2026 年 10 月 25 日实际执行并通过：

```powershell
cmake --build .work/build/ChatServerProtocol-msvc --config Release --parallel 4
ctest --test-dir .work/build/ChatServerProtocol-msvc -C Release --output-on-failure
python -B .work/stage04-unit04-tail/smoke.py
cmake --build .work/build/ChatServerProtocol-msvc --config Debug --target ChatProtocolTest --parallel 4
ctest --test-dir .work/build/ChatServerProtocol-msvc -C Debug --output-on-failure
```

工具链继续使用 Visual Studio 18 x64、MSVC `19.50.35730.0`。Release 构建成功，Release 和 Debug CTest 分别为 `1/1` 通过；Debug 的协议库同时启用内部接口断言。未故意触发断言终止，也未据此声称已验证误用接口的错误处理。

TCP 验收复用单元 4 的脚本场景，日志另存 `.work/stage04-unit04-tail/`，未覆盖旧验收文件。结果为：半头与半体完整到齐才取帧，连接间残片独立；14 字节实际单次读取中拆出 2 帧；完整帧后半帧继续补齐；1024 字节 body 跨两次读取；3 种非法头只关闭各自连接；旧连接仍可继续解析。半帧 EOF 日志记录 pending 为 `2` 而不是含预备区的 `1026`，主动停止时空残片仍为 `0`；5 条 Session 全部析构，退出码为 `0`，端口释放。

本次没有新增业务功能，也没有性能测试。原单元 4 文档已标明初版接收路径为历史快照，其 ILV 手工发送步骤仍有效；请以本补充的 prepare/commit 说明理解当前实现。完成后等待用户验收，不自动推进下一单元。
