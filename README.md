# Personal AI Agent 辅助多节点分布式 IM 即时通讯数据平台

UUchat 是一个面向学习、演示和求职展示的多节点即时通信系统。服务端使用 C++20、MSVC、Boost.Asio、Boost.Beast、MySQL 和 Redis，客户端使用 Qt。项目在多 ChatServer 之间维护节点与 Session 位置，并根据收件人所在实例完成私聊消息的本机投递或跨节点转发。

项目在私聊页面接入了 Personal AI Agent 辅助功能。客户端可以把用户确认过的最近 20 条私聊文本发送给 OpenAI 兼容模型接口，生成对话摘要、明确待办和回复草稿。回复草稿需要用户确认后才会放入输入框，最终仍由原有聊天发送流程发送。

## 主要能力

- GateServer：HTTP 注册、登录、Token 签发和 ChatServer 节点分配。
- StatusServer：通过 Redis 维护 ChatServer 节点租约和用户 Session 位置。
- ChatServer：TCP/ILV 长连接、Session 生命周期、心跳、好友关系、消息持久化和跨节点私聊。
- MySQL：保存账号、好友关系和聊天记录。
- Redis：保存 Token、在线位置租约和跨节点定向消息通道。
- Qt 客户端：登录、好友、私聊、历史消息和 Personal AI Agent 辅助。

## 快速了解和运行

面向第一次使用者的完整教程见 [Personal AI Agent 使用与演示教程](docs/personal-ai-agent-im-user-guide.md)，其中包括依赖关系、启动命令、演示顺序、分布式消息路径和 AI 私聊辅助的使用方法。

源码学习资料见：

- [项目文档索引](docs/README.md)
- [阶段七：多节点与并发出口](docs/handoff/stage-07-concurrency-exit.md)
- [阶段八：Personal AI Agent 私聊辅助出口](docs/handoff/stage-08-private-chat-assistant-exit.md)
- [阶段八 AI 单元目录](docs/lessons/stage-08/)
- [Qt 客户端说明](client/UUchat/README.md)

服务端使用 C++20 和 MSVC 构建，项目构建产物、依赖和本机数据库统一放在 `.work`，不会提交到仓库。当前主要验证环境是 Windows 同机多进程；Linux 部署、压力容量和生产级可靠消息仍属于后续工作。

## AI 配置

客户端从程序旁的 `config.ini` 读取模型端点和模型名，从运行时环境变量 `UUCHAT_LLM_API_KEY` 或首次使用时的输入框读取 API Key。不要把真实 API Key、数据库密码、Token 或个人聊天内容提交到仓库。

当前配置示例：

```ini
[LLM]
endpoint = https://api.deepseek.com/chat/completions
model = deepseek-chat
```

该客户端直连模型接口的方案适合个人本地演示；多用户部署时，应把模型请求移到受控服务端并重新设计密钥管理、访问权限和隐私边界。

## 项目边界

项目重点是服务端架构、异步网络、Session 生命周期、节点目录和消息路由的学习。群聊、图片文件、语音视频、自动重连、可靠消息重投和生产环境安全部署尚未作为当前交付范围。Redis Pub/Sub 负责在线实时通知，但不提供端到端可靠投递；聊天记录通过 MySQL 持久化并可在客户端重新读取。
