# 阶段 00 环境与项目勘察出口

日期：2026 年 10 月 19 日

## 已完成

- 已定位客户端原目录：`D:\code-test\Qt\UUchat`，并复制到工作区 `client\UUchat`。
- 已确认存在 Git 仓库，当前分支为 `master`。
- 已确认客户端包含 Qt Widgets、Qt Network、CMake 和配置文件。
- 已确认存在 Qt Creator Debug 构建目录。
- 已用现有构建目录重新构建，目标 `UUchat` 构建成功。
- 已读取两篇服务器笔记，并完成 HTTP GateServer 与 ILV ChatServer 的职责拆分。
- 已扫描工作区中的 `base` 和 `concurrent` 参考资料；确认它们主要是基础 C++ 与并发专题，不是完整聊天项目服务端源码。

## 实际核验到的工具链

| 项目 | 当前核验结果 | 证据 |
|---|---|---|
| Qt | Qt 6.11.0 MinGW 64 位 | `CMakeCache.txt` 中的 `Qt6_DIR` |
| C++ 编译器 | `D:\Qt\Tools\mingw1310_64\bin\g++.exe` | `CMakeCache.txt` |
| 构建生成器 | MinGW Makefiles | `CMakeCache.txt` |
| 构建类型 | Debug | `CMakeCache.txt` |
| 客户端构建 | 成功 | 2026-10-19 重新构建 |
| Boost、Beast、Redis、MySQL、Node.js、gRPC、Protobuf | 本轮未作为客户端构建依赖核验 | 需要服务器阶段单独核验 |

## 当前阶段出口判断

阶段 00 可以结束，项目可以进入阶段 A：建立最小 Beast GateServer，并优先完成 `/get_varifycode` 的端到端联调。

## 进入阶段 A 前的固定约定

- 不覆盖 `D:\code-test\Qt\UUchat` 中用户已有未提交修改。
- 独立服务器代码放在 `D:\cppsoft\codex\ChatGPT\UUchat\server`。
- GateServer 使用 HTTP + JSON；ChatServer 使用 Asio TCP + ILV。
- 第一轮服务器实现先以可重复联调为目标，随后再接入 Redis、MySQL、Node.js 和 gRPC。
- 参考资料只用于理解问题和审查历史写法；最终项目逐模块采用现代 C++ 的 RAII、明确所有权、可停止线程、边界检查和可测试接口。
- 每完成一条业务闭环，先构建、启动、联调和记录，再进入下一条。

