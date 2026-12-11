# 阶段八单元 1：建立异步大模型 HTTP 客户端

本单元为 Qt 客户端增加 OpenAI 兼容的 Chat Completions 调用。当前聊天系统的 ILV/TCP 连接只负责即时消息；大模型调用属于独立的 HTTPS 请求，因此由单独的 `LlmClient` 管理，不把 HTTP 状态塞进 `ChatConnection`，也不改 ChatServer 协议。

## 从接口边界开始

`client/UUchat/llmclient.h` 声明 `LlmClient`，并让它作为 `QObject` 子类提供 `request_assistance()`、`is_ready()` 和两个结果信号。它的职责很窄：接受 system 指令与用户上下文，发送一次请求，再返回助手文字或错误。调用方不拿 `QNetworkReply`，不依赖 JSON 解析细节。

成员按生命周期分成两类。`QNetworkAccessManager network_` 由客户端对象直接持有，在 Qt 事件循环中管理异步请求；`endpoint_`、`model_`、`api_key_` 是请求配置；`requesting_` 表示是否有尚未结束的调用。没有新增线程，因为 Qt Network 本身会异步等待 I/O，UI 线程无需阻塞。

## 配置如何进入请求

构造函数从程序目录的 `config.ini` 读取 `[LLM] endpoint` 与 `model`，密钥单独从环境变量 `UUCHAT_LLM_API_KEY` 读取。这个边界让模型服务地址可替换，也避免把密钥写进 Git 跟踪的配置。当前默认地址是 OpenAI Chat Completions 端点，模型名是可编辑默认值；不同兼容服务可能要求调整地址、模型或额外请求头。

`request_assistance()` 把指令和上下文编码成 `messages` 数组，再加上 `model` 与温度参数。接着创建 JSON `QNetworkRequest`，附上 `Authorization: Bearer ...`，调用 `network_.post()`。Qt 立即返回 `QNetworkReply*`，真实网络等待在事件循环中推进；`finished` 信号捕获 reply 并调用 `handle_reply()`。捕获的 reply 由 `QNetworkAccessManager` 管理，本类在读取完成后调用 `deleteLater()`。

`is_ready()` 检查请求所需配置和在途状态。它不是复杂的健康检测：只决定界面能否发出调用。请求成功后 `handle_reply()` 先收取正文和网络错误，再释放 reply；网络错误经 `request_failed` 返回。成功响应按 OpenAI 兼容结构读取 `choices[0].message.content`，没有可显示文字就反馈一个简短接口错误，否则发出 `request_finished`。

## 本单元边界

`CMakeLists.txt` 把两个新源文件加入 Qt 目标；复用已有 Qt Network，因此不增加第三方库。`config.ini` 增加 `[LLM]` 默认端点与模型。程序还没有 UI 入口，不能仅凭客户端构建成功就声称真实模型调用通过；真实调用需要可访问的兼容服务和用户自己的 API Key。

调用顺序可以复述为：

```text
业务调用者
  -> LlmClient::request_assistance(instruction, context)
  -> QNetworkAccessManager::post
  -> Qt 事件循环等待 HTTPS
  -> QNetworkReply::finished
  -> handle_reply
  -> request_finished(answer) 或 request_failed(reason)
```

本单元只改客户端内部，不改变 GateServer、ChatServer、数据库或现有客户端聊天帧协议。
