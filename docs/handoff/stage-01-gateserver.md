# 阶段 01 GateServer 最小 HTTP 闭环交接

日期：2026 年 10 月 21 日

## 产出

服务器代码位于：

`D:\cppsoft\codex\ChatGPT\UUchat\server\GateServer`

主要文件：

- `CMakeLists.txt`：C++20、Boost 1.91.0、nlohmann/json 和 Windows 链接配置；
- `include/const.h`：错误码、请求体上限和验证码有效期；
- `include/Server.h`、`src/Server.cpp`：监听端口和异步 accept 循环；
- `include/HttpConnection.h`、`src/HttpConnection.cpp`：单条 HTTP 连接的读取、超时、响应和关闭；
- `include/LogicSystem.h`、`src/LogicSystem.cpp`：路由表、健康检查和验证码业务；
- `src/main.cpp`：端口参数、信号处理和服务启动；
- `config.ini`：网关配置样例；
- `README.md`：构建、运行和手工验证步骤。

当前实现刻意采用单线程 `io_context`、一次请求一次响应和进程内验证码。这样可以先把 Beast 的异步执行顺序、连接生命周期、路由分层和错误响应讲清楚；多线程、strand、逻辑线程和发送队列属于后续 ChatServer 阶段。

## 当前接口

### `GET /health`

返回：

```json
{"error":0,"msg":"ok"}
```

### `POST /get_varifycode`

请求：

```json
{"email":"user@example.com"}
```

成功响应包含：

```json
{
  "error": 0,
  "email": "user@example.com",
  "code": "六位验证码",
  "expire_seconds": 300
}
```

当前验证码只保存在进程内存，开发模式下写入控制台并返回给客户端，便于联调。正式版本需要替换为 Redis 和邮件服务。

## 实际验证

- 使用 `C:\mingw64\bin\g++.exe` 15.2.0；
- 使用本机 Boost 1.91.0 头文件；
- 使用本机 `nlohmann/json.hpp`；
- CMake 配置和构建成功；
- `GET /health` 实际返回 `{"error":0,"msg":"ok"}`；
- 合法邮箱的 `POST /get_varifycode` 实际返回成功 JSON、六位验证码和 `expire_seconds: 300`；
- 非法 JSON 实际返回 HTTP 400 和错误码 1001；
- 非法邮箱实际返回 HTTP 400 和错误码 1002；
- 未知 HTTP 方法实际返回 HTTP 405；
- 未知路径实际返回 HTTP 404；
- 服务器收到 Ctrl+C 后正常结束。

## 下一步

下一步由 AI 修改客户端注册窗口，并由用户验收接口行为：

1. 在验证码成功回包中显示成功提示，并启动倒计时；
2. 把服务器返回的 `code` 仅用于开发联调，正式版本移除回包中的验证码；
3. 补齐注册提交字段和 `POST /user_register` 契约；
4. 再补登录请求、Token 和主窗口切换。

不要在这一阶段把 Node.js、gRPC 和 ChatServer 混入 GateServer 的最小接口；先让验证码和注册页面完成可重复联调，再接入 Redis 的验证码过期存储。用户重点参与服务端契约、状态流转、边界条件和错误处理的设计与讲解。

