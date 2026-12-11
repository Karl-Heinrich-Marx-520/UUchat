#pragma once

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace uuchat::chat {

// 共享一个 io_context，由固定数量的线程并发执行其中的网络回调。
class AsioThreadPool final {
public:
    // 创建 work guard；线程在 start() 中启动，保证外部对象已完成构造。
    explicit AsioThreadPool(std::size_t thread_count);

    // 线程池只启动一次；异常回调由工作线程调用，调用方负责请求服务退出。
    void start(std::function<void()> on_exception);

    // 释放 work guard 后等待所有 I/O 线程自然退出。
    void stop();

    // 返回线程池拥有的 io_context；必须在 start() 前完成网络对象配置。
    boost::asio::io_context& io_context() noexcept;

    // 将工作线程捕获的异常重新交给 main 的终止边界。
    void rethrow_if_error();

    ~AsioThreadPool();

private:
    // 在单个工作线程中运行 io_context；异常不能越过 std::thread 入口。
    void run();

    boost::asio::io_context io_context_;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_guard_;
    std::size_t thread_count_;
    std::function<void()> on_exception_;
    std::mutex error_mutex_;
    std::exception_ptr error_;
    std::vector<std::thread> threads_;
};

} // namespace uuchat::chat
