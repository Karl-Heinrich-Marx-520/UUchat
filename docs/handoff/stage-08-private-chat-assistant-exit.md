# 阶段八：大模型私聊辅助出口记录

日期：2026 年 12 月 11 日。开发分支：`stage/08-llm-private-assistant`。基础提交：`020b04e`，阶段内单元按 Git 提交顺序记录。

状态：客户端功能已实现，Qt 构建通过；已配置 DeepSeek 官方端点 `https://api.deepseek.com/chat/completions` 和 `deepseek-chat`。2026 年 12 月 11 日真实 API 请求返回 HTTP 200，响应模型标识为 `deepseek-flash`。新增的 3 个好友账号和 5 条 Alice 私聊样例已建立并通过现有协议读写。申请表、评选办法和汇总表保持只读。

## 功能范围

本阶段在既有 Qt 私聊页增加 3 种大模型辅助：当前私聊摘要、明确待办提取、回复草稿。助手默认取本机当前会话最近 20 条消息，用户可以在发送前检查和编辑文本。摘要与待办只展示；回复草稿还需用户确认才会放入输入框，之后仍由用户主动发送。模型结果不直接进入聊天 TCP 连接。

## 对象与调用路径

| 对象 | 职责与数据边界 |
|---|---|
| `LlmClient` | 读取程序配置和进程环境密钥，通过 Qt Network 异步调用 DeepSeek Chat Completions 接口，解析助手文本 |
| `LlmAssistant` | 将最近 20 条消息整理为含说话人标签的上下文，为摘要、待办、回复草稿选择系统指令 |
| `ChatPage` | 显示任务入口和可编辑预览，处理用户提交、结果展示与草稿确认 |

入口顺序为 `ChatPage::request_ai_assistance()` → `LlmAssistant::context_preview()` → 用户检查/编辑 → `LlmAssistant::assist()` → `LlmClient::request_assistance()` → Qt 异步 reply → `handle_reply()` → 助手结果信号 → ChatPage 展示。详见 `docs/lessons/stage-08/` 中单元 1–3。

模型请求由桌面客户端直接发往外部 API，不经过 UUchat GateServer 或 ChatServer。API Key 从运行时环境变量 `UUCHAT_LLM_API_KEY` 读取，不写入源码或 `config.ini`。该方案适用于本地个人演示；多用户部署需要另行设计服务端凭据和请求代理。

## 构建与运行

本地构建沿用 `client/UUchat/README.md` 的 Qt 6.11.0 MinGW 客户端 Kit 和项目 `.work/client-build` 构建目录。独立客户端交付包位于 `D:/cppsoft/codex/UUchat-scholarship-2026/UUchat-client/`，包含 Qt 运行库、平台插件、SQLite 驱动、TLS 后端和界面资源。解压/复制整个目录后直接运行 `UUchat.exe`；打开私聊并点击 AI 按钮，首次使用时在密码框输入 API Key，进程内复用，退出后清除。配置文件中的 `[LLM] endpoint` 与 `model` 指向 DeepSeek 官方接口。登录和聊天仍需要连接阶段七中的 GateServer、ChatServer、MySQL、Redis 与 StatusServer。

## 验证与限制

- 已在 2026 年 12 月 11 日运行 `cmake --build .work/client-build --parallel 4`，Qt 客户端构建成功。
- 已向 DeepSeek 官方 Chat Completions 发出最小请求和 Alice 演示私聊摘要请求，均返回 HTTP 200，响应模型标识 `deepseek-flash`。Qt 界面请求已实现，但尚未在 GUI 中完整点击验收三种任务。
- 不同厂商兼容性和模型输出质量未作系统性评估。
- 模型端点按配置提供。接口错误在客户端显示后可重试；目前没有流式输出、历史摘要存储、服务端代理或 AI 结果持久化。
- 文本发往第三方前用户可编辑，但应用无法替用户判断其中的敏感信息；应删去不需要提供给模型的内容。
