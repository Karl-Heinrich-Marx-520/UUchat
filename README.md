# Personal AI Agent 辅助多节点分布式 IM 即时通讯数据平台

UUchat 是一个将**多节点即时通信**与**大模型私聊辅助**结合的 C++ 服务端学习与演示项目。系统由 GateServer、StatusServer 和多个 ChatServer 协作提供登录、节点分配、在线位置管理、私聊消息持久化与跨节点投递；Qt 客户端则把大模型能力嵌入真实私聊流程，帮助用户总结对话、提取待办并生成可审核的回复草稿。

## 项目亮点

### 多节点分布式即时通信

多个 ChatServer 可以同时接收客户端长连接。GateServer 完成账号认证后，通过 StatusServer 的有效节点目录为用户分配 ChatServer；用户完成 TCP Token 认证后，ChatServer 将 Session 位置登记到共享目录。

发送私聊消息时，服务端先将消息保存到 MySQL，再查询收件人当前所在的 ChatServer。收件人在本机时直接投递；位于其他实例时，通过 Redis Pub/Sub 发布到目标实例专属频道，由目标 ChatServer 找到本机 Session 并发送给客户端。在线状态查询也使用共享 Session 位置目录，因此不依赖单台 ChatServer 的本地连接表。

```text
Qt 客户端
  ├─ HTTP 登录 ─> GateServer ─> StatusServer：选择有效 ChatServer
  ├─ TCP/ILV ───> ChatServer A、B、C：认证、会话和消息业务
  └─ HTTPS ─────> 大模型 API：私聊摘要、待办和回复草稿

ChatServer ── gRPC ──> StatusServer ──> Redis：节点与 Session 位置租约
ChatServer ──────────> Redis Pub/Sub：跨实例定向通知
GateServer / ChatServer ────────────> MySQL：账号、好友与消息持久化
```

项目已在 Windows 同机多进程环境中验证 3 个 ChatServer 实例之间的定向私聊和好友通知：通知到达目标实例上的连接，不发送给无关节点。这里展示的是多实例协作和消息路由，不代表已经完成压力容量测试或生产级高可用部署。

### Personal AI Agent 私聊辅助

打开私聊后，用户可以选择**总结私聊、提取待办、生成回复草稿**。客户端默认整理当前会话最近 20 条消息，并在请求前展示可编辑预览；用户决定哪些内容发给外部模型。模型结果不会直接发送：摘要和待办只作为辅助信息展示，回复草稿需要用户确认后才会填入输入框，之后仍由用户手动发送。

```text
当前私聊最近 20 条
  -> 用户检查与编辑上下文
  -> Qt 异步 HTTPS 请求模型
  -> 摘要 / 待办 / 回复草稿
  -> 用户审核并决定是否采用
```

AI 请求由桌面客户端直接发送到配置的 OpenAI 兼容模型接口，不经过 UUchat 服务端，也不写入 UUchat 聊天记录。当前实现面向个人本地演示；模型输出可能不准确，发送前应检查内容并移除不需要提交的个人信息。

## 技术组成

| 模块 | 主要职责 | 技术 |
|---|---|---|
| GateServer | HTTP 注册登录、Token 签发、ChatServer 节点分配 | C++20、Boost.Asio、Boost.Beast、nlohmann/json |
| StatusServer | 节点目录、Session 位置与在线状态查询 | C++20、gRPC、Protocol Buffers、Redis |
| ChatServer | TCP 长连接、ILV 帧、会话生命周期、好友和消息业务、跨节点投递 | C++20、Boost.Asio、MySQL、Redis Pub/Sub |
| 数据存储 | 账号、好友关系、私聊消息、Token 与在线租约 | MySQL、Redis |
| Qt 客户端 | 登录、联系人、私聊、历史和 AI 辅助交互 | Qt、Qt Network |
| 模型接口 | 对已确认的私聊上下文生成辅助结果 | OpenAI 兼容 Chat Completions API |

## 快速开始

第一次使用请从[Personal AI Agent 使用与演示教程](docs/personal-ai-agent-im-user-guide.md)开始。教程包含环境关系、服务器启动顺序、演示账号使用、3 节点私聊演示、AI 功能操作和面向评审的讲解顺序。

源码与设计资料：

- [项目文档索引](docs/README.md)
- [阶段七：多节点与并发出口](docs/handoff/stage-07-concurrency-exit.md)
- [阶段八：Personal AI Agent 私聊辅助出口](docs/handoff/stage-08-private-chat-assistant-exit.md)
- [阶段八 AI 教学单元](docs/lessons/stage-08/)
- [Qt 客户端说明](client/UUchat/README.md)

服务端使用 C++20 和 MSVC 构建。项目当前开发环境为 Windows；构建目录、依赖和本机数据库位于 `.work`，不纳入仓库。跨机器部署和 Linux 部署需要自行配置可达地址、网络规则、运行依赖与安全传输。

## 配置 AI 接口

客户端从程序目录的 `config.ini` 读取端点和模型名称：

```ini
[LLM]
endpoint = https://api.deepseek.com/chat/completions
model = deepseek-chat
```

API Key 可通过运行时环境变量 `UUCHAT_LLM_API_KEY` 提供，或在客户端首次调用 AI 功能时输入。首次输入的密钥只保存在当前客户端进程内存中，退出后清除。请勿提交真实 API Key、数据库密码、Token、演示账号密码或个人聊天内容。

## 当前范围与限制

项目当前重点是多节点目录、Session 位置、异步网络、消息路由、持久化和私聊 AI 辅助。Redis Pub/Sub 用于在线实时通知，但不保证可靠重投；MySQL 持久化消息供客户端之后读取。当前没有压力容量结论，也没有实现生产级高可用、群聊后端、文件传输、自动重连或服务端模型代理。详细实现边界和验证范围见阶段出口文档。
