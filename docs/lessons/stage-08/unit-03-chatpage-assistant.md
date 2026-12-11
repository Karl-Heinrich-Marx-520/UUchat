# 阶段八单元 3：在私聊页面使用大模型辅助

前两个单元提供模型请求与上下文整理。本单元把它们接到已有聊天页，完成“选任务、检查发送内容、等待结果、由用户决定是否使用”的完整客户端流程。服务端消息协议和聊天业务没有变化。

## 先接入对象，再提供入口

`chatpage.h` 前置声明 `LlmAssistant`，并在 `ChatPage` 中增加一个由页面 QObject 子树拥有的 `assistant_`。`chatpage.cpp` 构造列表初始化该对象，异步请求的生命周期因此与聊天页一致。不会在 `MainWindow` 或全局单例中保存模型上下文。

工具栏加入“AI 私聊辅助”按钮和 3 个动作：总结私聊、提取待办、生成回复草稿。菜单回调只把任务标签交给 `request_ai_assistance()`，UI 控件不直接构造模型请求。`update_controls()` 复用当前会话的连接状态，并调用 `assistant_->is_ready()` 禁用不具备密钥或已有在途请求的按钮。

## 预览是用户确认的边界

`request_ai_assistance()` 先检查当前私聊、连接和助手状态，再从 `conversations_` 找到本地消息。没有消息时直接说明无法分析。`context_preview()` 负责裁出最近 20 条并标注说话人；页面把结果放进可编辑的 `QPlainTextEdit` 对话框，明确说明内容将发送到外部模型。

用户取消时不发请求。用户确认后，页面将按钮置为不可用，提示正在请求，然后调用 `assistant_->assist(task, preview)`。请求只拿对话框中用户最终留下的文本，因此删除某些消息后，这些内容不会离开客户端。

## 结果如何回到聊天

构造阶段只连接一次 `answer_received` 与 `request_failed`，不在每次调用时叠加临时信号连接。摘要和待办用普通信息窗口展示。回复草稿先显示完整模型文本，并以默认“不采纳”的选择询问用户；用户确认后才把文本放入编辑框，仍需点击发送或使用快捷键完成原有聊天发送流程。任何模型结果都不会直接进入 `ChatConnection::send_message()`。

失败路径显示网络或接口返回原因，恢复按钮状态后可重试。用户退出聊天页时，Qt 对象树销毁助手和其网络管理器，未完成请求的回调接收者随对象销毁自动断开。

## 完整调用顺序

```text
ChatPage 菜单动作
  -> request_ai_assistance(task)
  -> 从当前 Conversation 读取消息
  -> LlmAssistant::context_preview（最近 20 条）
  -> 用户检查并编辑预览
  -> LlmAssistant::assist(task, context)
  -> LlmClient::request_assistance(system, context)
  -> QNetworkAccessManager 异步请求
  -> LlmClient 解析结果
  -> LlmAssistant 附上任务标签并发信号
  -> ChatPage 展示结果 / 询问是否填入草稿
  -> 用户自行决定是否走现有发送路径
```

## 运行配置

程序目录的 `config.ini` 可设置：

```ini
[LLM]
endpoint = https://api.deepseek.com/chat/completions
model = deepseek-chat
```

打开私聊后点击“AI 私聊辅助”。首次使用时，界面以密码框读取 DeepSeek API Key 并仅保存在当前客户端对象内存中。同一进程后续请求复用该密钥，退出客户端后清除，不要求单独启动脚本或环境变量。

```powershell
$env:UUCHAT_LLM_API_KEY = '你的服务密钥'
Start-Process -FilePath .work/client-build/UUchat.exe
```

密钥不会写入 `config.ini` 或程序源码。Chat Completion 请求直接从桌面客户端发给模型服务，密钥会在当前演示电脑的进程环境中使用；这适合个人本地演示，不适合作为多用户生产系统的密钥托管方案。若使用其他兼容服务，应同时确认其隐私政策、API 路径和模型名。

## 当前验证状态

Qt 客户端构建已通过。2026 年 12 月 11 日使用 DeepSeek 官方接口、模型名 `deepseek-chat` 和用户提供的 Key 实际收到 HTTP 200，响应中的模型标识为 `deepseek-flash`。摘要、待办和回复草稿仍需在客户端配置生效后结合私聊界面演示验收；单次 API 请求不代表模型输出始终准确。服务端私聊主链路的阶段七验收是既有事实，与本次模型调用验收分开记录。
