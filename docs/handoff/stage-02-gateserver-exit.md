# 阶段 02 GateServer HTTP 网关出口

日期：2026 年 10 月 21 日

分支：`stage/02-gateserver`

## 教程或笔记中的设计

Boost.Asio 负责 TCP 异步收发，Boost.Beast 负责 HTTP 报文解析、请求对象、响应对象和序列化。回调式短连接会话通常由连接对象持有 socket、`flat_buffer`、request、response 和超时计时器，并在每个异步回调中捕获 `shared_from_this()` 保证对象活到操作完成；一次会话按“异步读取 -> 路由处理 -> 异步写响应 -> 关闭连接”执行。

长连接、请求流水线、响应队列、strand 和多线程 `io_context` 属于后续 TCP ChatServer 的学习内容，不能直接套用到当前 GateServer。

## 当前项目已经实现的内容

- `Server` 负责监听端口、异步 `accept` 循环和停止监听。
- `HttpConnection` 负责单条 HTTP 连接的请求读取、30 秒读超时、响应写出和 socket 关闭。
- `LogicSystem` 负责 GET/POST 路由表、`GET /health` 和 `POST /get_varifycode`。
- `const.h` 集中定义错误码、16 KiB 请求体上限和 300 秒验证码有效期。
- GateServer 使用单线程 `io_context`、一次请求一次响应和进程内验证码；开发模式把验证码写入日志并回传。
- Qt 注册窗口已接通验证码请求回包：成功时显示开发验证码并按 `expire_seconds` 倒计时，HTTP 业务错误仍解析 JSON；配置文件按可执行文件目录读取，未知请求 ID 不再调用空回调。

## 本机实际验证过的结果

工具链和构建：

- MinGW g++ 15.2.0；CMake 4.3.3；Boost 1.91.0；C++20。
- GateServer 配置和构建成功：`cmake -S server/GateServer -B .work/gate-build -G "MinGW Makefiles" -DCMAKE_CXX_COMPILER=C:/mingw64/bin/g++.exe`，随后 `cmake --build .work/gate-build --parallel 4`。
- Qt 客户端构建成功：`cmake --build .work/client-build --parallel 4`。

接口：

- `GET /health` 返回 HTTP 200 和 `{"error":0,"msg":"ok"}`。
- 合法邮箱的 `POST /get_varifycode` 返回 HTTP 200、六位验证码和 `expire_seconds: 300`。
- 非法 JSON 返回 HTTP 400、错误码 `1001`。
- 非法邮箱返回 HTTP 400、错误码 `1002`。
- 未知路径返回 HTTP 404、错误码 `1003`。
- 未知方法 `PUT` 返回 HTTP 405。
- 20,012 字节请求体返回 HTTP 413；该检查发生在 Beast 完整读取请求之后。

退出流程：

- 使用带控制台的 GateServer 进程发送 Ctrl+C 后进程结束，监听端口释放。
- 服务器启动失败和异步 accept/read/write 错误会进入日志或 `main` 的统一异常处理。

## 尚未验证或暂不实现的内容

- Qt 窗口的鼠标点击、弹窗和倒计时需要用户在本机启动客户端做最后手工验收；客户端工程构建和 HTTP 契约已验证。
- 当前没有 `/user_register`、登录、Token、MySQL、Redis、SMTP、gRPC 或 Node.js 服务。
- 验证码只保存在 GateServer 进程内存，重启后丢失；开发响应中的 `code` 仅用于联调，正式版本必须移除。
- 当前是短连接模型，响应写阶段没有独立写超时，也不支持 HTTP keep-alive；这些问题不阻塞当前最小网关闭环，但进入生产化或长连接阶段前需要重新设计。

## 本阶段提交

- `dd9c5d0 feat: connect registration verification code flow`

## 下一步

阶段二的 GateServer 最小 HTTP 闭环已完成，可以进入阶段三。阶段三先稳定验证码契约，再评估 Redis TTL、验证码服务和 gRPC 是否值得加入；不要把 ChatServer 的 TCP、ILV、strand 或逻辑线程提前混入 GateServer。
