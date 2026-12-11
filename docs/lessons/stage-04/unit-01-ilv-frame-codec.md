# 阶段 4 单元 1：ILV 帧协议与编解码器

日期：2026 年 10 月 24 日

本单元先建立 ChatServer 与 Qt TCP 客户端共同使用的最小消息边界。当前仓库还没有 ChatServer、Session 或 TCP 客户端管理类，因此本单元只实现协议层，不提前加入网络监听、连接生命周期、发送队列、strand、逻辑线程或 Token 校验。

本单元参考根目录 `参考/Boost.Asio 学习(4)：一个完备的异步服务器.md` 中的 ILV 字段顺序、大端序和长度边界处理。该笔记还覆盖 Session 状态机、发送队列、多线程、strand、逻辑线程和受控退出；这些内容会按依赖顺序拆成后续小单元，本次不照搬其单例、线程池和并发结构。

## 本单元目标

TCP 提供的是有序字节流，不保证一次发送对应一次接收。一次读取可能只得到半个消息，也可能同时得到多个消息。协议层需要把字节流恢复成独立的业务帧。本项目采用 ILV 格式：

```text
+----------------+-------------------+----------------------+
| message_id 2 B | body_length 2 B   | body                  |
+----------------+-------------------+----------------------+
      大端序            大端序          body_length 字节
```

`message_id` 使用 `uint16_t`，值不能为 `0`；`body_length` 使用 `uint16_t`，当前限制为 `1` 到 `1024` 字节。协议层只检查非 0 的消息 ID，不把尚未确定的业务消息 ID 表写进编解码器。参考笔记中的最大 ID 示例为 `1024`，而参考客户端规划包含 `1030`，因此这里保留全部非 0 的 `uint16_t` 范围，业务路由在后续单元另行决定。

## 对象关系和执行顺序

`encode_frame` 接收消息 ID 和消息体。它先检查 ID 与消息体长度，再分配 `4 + body.size()` 字节的连续缓冲区，把两个字段按网络字节序写入前 4 字节，最后复制消息体。返回的 `std::vector<char>` 可以直接转换为 Asio 的 buffer，也便于后续 Qt 客户端追加到 `QByteArray`。

`FrameDecoder` 持有一段尚未切出完整帧的字节。网络层每次收到数据后调用 `append`，这个函数只追加字节，不假设输入正好是一帧。随后循环调用 `try_pop`：

1. 少于 4 字节时，说明头部还没有收齐，函数返回空值并保留全部数据。
2. 头部收齐后，先按大端序读取 ID 和 body 长度，再检查 ID 非 0、长度在协议范围内。
3. 如果当前缓冲区还没有 `4 + body_length` 字节，说明消息体是半包，函数返回空值并等待下一次 `append`。
4. 如果完整帧已经到齐，函数复制出消息体，删除这帧占用的前部字节并返回 `Frame`。缓冲区若还剩数据，下一次 `try_pop` 就会继续解析后面的帧，这就是处理粘包的关键。

编解码器故意不依赖 `boost::asio`。它只处理协议数据，因此可以在没有 socket、线程和异步回调的情况下测试字节序、半包、粘包和非法长度。后续 Session 只负责把 `async_read_some` 得到的字节交给它，并把返回的 `Frame` 交给业务层。

## 代码变化

`server/ChatServer/include/MessageProtocol.h` 定义协议常量、`Frame`、`ProtocolError`、编码函数和增量解码器接口。`Frame` 是完整业务消息的值对象；`FrameDecoder::buffer_` 是跨多次网络读取保留的残片，因此它的生命周期应当与一条 TCP Session 一致。

`server/ChatServer/src/MessageProtocol.cpp` 用手动移位写入和读取 16 位整数，明确展示大端序，不依赖平台字节序。`try_pop` 只在确认完整帧后才删除缓冲区前部，因此半包不会丢失；解析异常抛出 `ProtocolError`，由后续 Session 在协议边界统一关闭连接，避免在编解码器内部加入网络操作。

`server/ChatServer/tests/MessageProtocolTest.cpp` 覆盖 4 类行为：固定字节序、头部和消息体分片、两个帧合并到一次输入、编码和解码对非法 ID 或长度的拒绝。测试使用标准库断言，不引入测试框架，保持本单元依赖最小。

`server/ChatServer/CMakeLists.txt` 创建 `ChatProtocol` 静态库和 `ChatProtocolTest` 可执行文件，并注册 CTest。这个目标暂时叫 `ChatServerProtocol`，因为本单元还没有服务器监听和 Session。

## 验收条件

- `encode_frame(1001, "hi")` 产生 `03 E9 00 02 68 69`。
- 解码器分多次收到头部和消息体时，只在完整帧到齐后返回消息。
- 一次追加两个连续帧时，可以按顺序取出两个消息。
- ID 为 `0`、空消息体和超过 `1024` 字节的消息都会触发 `ProtocolError`。
- `ChatProtocolTest` 构建并通过 CTest。

## 实际验证

本单元使用与 GateServer 和 gRPC 一致的 MSVC 工具链：CMake `4.3.3`、Visual Studio `18 Community`、MSVC `19.50.35730.0`、Windows SDK `10.0.26100.0`，生成器为 `Visual Studio 18 2026`，目标架构为 x64。构建产物位于 `.work/build/ChatServerProtocol-msvc/`。

以下命令于 2026 年 10 月 24 日执行并通过：

```powershell
cmake -S server/ChatServer -B .work/build/ChatServerProtocol-msvc -G "Visual Studio 18 2026" -A x64
cmake --build .work/build/ChatServerProtocol-msvc --config Release --parallel 4
ctest --test-dir .work/build/ChatServerProtocol-msvc -C Release --output-on-failure
```

CTest 结果为 `1/1` 项通过；协议库和测试程序均由 MSVC 构建成功。构建文件和产物都保存在项目根目录 `.work/` 下。
