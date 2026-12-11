#pragma once

#include "LogicContext.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>

namespace uuchat::chat {

// 拥有等量 worker 与独立 Context；启动后资源组不变，多个 Session 可并发选择入口。
class LogicRouter final {
public:
    // 创建 concurrency 组资源和 worker；与 AsioThreadPool 一样，0 按 1 处理。
    LogicRouter(std::size_t concurrency, const uuchat::storage::MySqlConfig& mysql_config);

    // 析构前等待已提交业务完成，再销毁它们借用的 Context。
    ~LogicRouter();

    // 资源不可复制，避免连接及分发器引用被复制到其他 Router。
    LogicRouter(const LogicRouter&) = delete;
    LogicRouter& operator=(const LogicRouter&) = delete;

    // 线程安全地轮询取一组；返回引用仅在 Router 存活期间有效，业务须 post 到其 executor。
    LogicContext& next() noexcept;

    // 返回实际 Context 数，也是 worker 数；构造完成后不再改变。
    std::size_t size() const noexcept;

private:
    // 必须先于 Context 构造；析构体先 join，成员逆序销毁时 Context 仍先于池释放。
    boost::asio::thread_pool pool_;
    std::vector<std::unique_ptr<LogicContext>> contexts_;
    std::atomic_size_t next_ = 0;
};

} // namespace uuchat::chat
