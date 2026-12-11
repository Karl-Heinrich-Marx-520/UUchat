# Personal AI Agent 辅助多节点分布式 IM 即时通讯数据平台

UUchat 将**多节点分布式即时通信**与**大模型私聊辅助**结合在一个 C++ 服务端学习与演示项目中。多个 ChatServer 通过共享节点和 Session 目录协作，按收件人实际在线位置投递私聊消息；Qt 客户端把 Personal AI Agent 能力放进私聊流程，帮助用户总结对话、提取待办并生成可审核的回复草稿。

## 项目亮点

### 多节点分布式即时通信

GateServer 负责注册、登录和 ChatServer 节点分配。StatusServer 通过 Redis 维护有效节点租约和用户 Session 位置。每个 ChatServer 管理自己的 TCP 长连接和会话状态。

发送私聊消息时，ChatServer 先把消息保存到 MySQL，再查询收件人所在的实例。收件人在本机时直接投递；位于其他实例时，通过 Redis Pub/Sub 发往目标实例专属频道，由目标 ChatServer 投递给本机 Session。

```text
Qt --HTTP 登录--> GateServer --gRPC 节点查询--> StatusServer
 |                                               └─ Redis 节点/Session 目录
 ├--TCP/ILV--> ChatServer A、B、C
 |              ├─ MySQL：账号关系与聊天记录
 |              └─ Redis Pub/Sub：跨节点定向通知
 └--HTTPS--> 模型接口：摘要、待办、回复草稿
```

项目已在 Windows 同机多进程环境中验证 3 个 ChatServer 的跨节点私聊和好友通知定向投递，通知不会发送给无关实例。该验证说明多节点路由可运行，不代表已经完成压力容量测试或生产级高可用部署。

### Personal AI Agent 私聊辅助

客户端可以从当前私聊最近 20 条消息生成摘要、提取待办或生成回复草稿。请求前用户可以检查和编辑上下文。模型结果不会直接发送：回复草稿需用户确认后才进入输入框，随后仍由用户手动发送。

```text
最近 20 条私聊消息
  -> 用户检查和编辑
  -> Qt 异步 HTTPS 请求模型
  -> 摘要 / 待办 / 回复草稿
  -> 用户审核并决定是否采用
```

模型请求由 Qt 客户端直接发送到 OpenAI 兼容接口，不经过 UUchat 服务端，也不写入 UUchat 聊天记录。该方案适合个人演示；发送前应移除不需要提供给第三方模型的个人信息，并检查模型生成内容。

## 技术组成

| 模块 | 职责 | 技术 |
|---|---|---|
| GateServer | HTTP 注册登录、Token 签发、节点选择 | C++20、Boost.Asio、Boost.Beast |
| StatusServer | 节点租约、Session 位置和在线状态查询 | C++20、gRPC、Protocol Buffers、Redis |
| ChatServer | TCP/ILV、长连接、私聊、好友和跨节点投递 | C++20、Boost.Asio、MySQL、Redis Pub/Sub |
| Qt 客户端 | 登录、好友、私聊、历史和 AI 辅助界面 | Qt、Qt Network |
| 模型接口 | 从用户确认的上下文生成辅助结果 | OpenAI 兼容 Chat Completions API |

## 选择一种使用方式

**想直接体验：** 下载 [UUchat v1.0.0 Windows x64 演示包](https://github.com/Karl-Heinrich-Marx-520/UUchat/releases/download/v1.0.0/UUchat-1.0.0-windows-x64.zip)。解压后双击 `启动UUchat.cmd`，按提示设置本机数据库密码即可启动客户端和 3 节点服务。需要 Docker Desktop，并在首次启动时联网下载 MySQL 8.4 与 Redis 7 镜像；AI 私聊辅助需自备 DeepSeek API Key。完整步骤见[使用与展示教程](docs/personal-ai-agent-im-user-guide.md)。

**想从源码构建：** 按[Windows 从源码构建教程](docs/build-from-source-windows.md)准备 MSVC、Qt、vcpkg、gRPC 和 Docker，再构建服务端与客户端。第一次使用者的启动、登录、分布式消息和 AI 演示流程见[Personal AI Agent 使用与展示教程](docs/personal-ai-agent-im-user-guide.md)。

构建输出、代码生成文件和本地中间产物位于被 Git 忽略的 `.work` 目录；Docker 数据保存在本机命名卷。源码仓库不包含编译器、依赖缓存或数据库文件。

## 文档入口

- [Windows 从源码构建](docs/build-from-source-windows.md)
- [使用与展示教程](docs/personal-ai-agent-im-user-guide.md)
- [项目文档索引](docs/README.md)
- [阶段七：分布式与并发出口](docs/handoff/stage-07-concurrency-exit.md)
- [阶段八：AI 私聊辅助出口](docs/handoff/stage-08-private-chat-assistant-exit.md)
- [阶段八 AI 教学单元](docs/lessons/stage-08/)
- [Qt 客户端说明](client/UUchat/README.md)

## AI 接口配置

客户端从程序旁的 `config.ini` 读取端点与模型名称；API Key 首次使用时在界面输入并只保存在客户端进程内存中，退出后清除。代码也支持环境变量 `UUCHAT_LLM_API_KEY`。

```ini
[LLM]
endpoint = https://api.deepseek.com/chat/completions
model = deepseek-chat
```

请勿把 API Key、数据库密码、Token、演示账号密码或个人聊天内容提交到仓库。

## 当前范围与限制

项目当前重点是节点发现、Session 位置、异步网络、消息路由、MySQL 持久化和私聊 AI 辅助。Redis Pub/Sub 用于在线通知，但不保证可靠重投；项目没有压力容量结论，也尚未实现生产级高可用、群聊后端、附件传输、自动重连或服务端模型代理。主要运行验证环境是 Windows 同机多进程。

