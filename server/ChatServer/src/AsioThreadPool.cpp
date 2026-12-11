#include "AsioThreadPool.h"

#include <algorithm>
#include <spdlog/spdlog.h>
#include <utility>

namespace uuchat::chat {

// work guard 先于线程存在，确保每个 run() 不会因暂时没有网络任务而返回。
AsioThreadPool::AsioThreadPool(std::size_t thread_count)
    : work_guard_(boost::asio::make_work_guard(io_context_)),
      thread_count_(std::max<std::size_t>(1, thread_count)) {}

// 配置完成后启动固定数量的 I/O worker；异常交给调用方的退出流程。
void AsioThreadPool::start(std::function<void()> on_exception) {
    on_exception_ = std::move(on_exception);
    threads_.reserve(thread_count_);
    for (std::size_t index = 0; index < thread_count_; ++index) {
        threads_.emplace_back([this] {
            run();
        });
    }
}

// 先释放 work guard，再 join；排队的关闭和注销任务仍有机会自然执行。
void AsioThreadPool::stop() {
    work_guard_.reset();
    for (auto& thread : threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
}

// 返回由线程池拥有的网络执行上下文。
boost::asio::io_context& AsioThreadPool::io_context() noexcept {
    return io_context_;
}

// 只在所有 I/O worker 已 join 后调用，避免异常对象仍被其他线程写入。
void AsioThreadPool::rethrow_if_error() {
    std::lock_guard lock(error_mutex_);
    if (error_) {
        std::rethrow_exception(error_);
    }
}

// 捕获回调异常，避免异常越过 std::thread 入口导致进程直接终止。
void AsioThreadPool::run() {
    spdlog::info("I/O worker started.");
    try {
        io_context_.run();
    } catch (...) {
        {
            std::lock_guard lock(error_mutex_);
            if (!error_) {
                error_ = std::current_exception();
            }
        }
        if (on_exception_) {
            on_exception_();
        }
    }
}

// 析构时补做停止，确保线程不会在 io_context 销毁后继续运行。
AsioThreadPool::~AsioThreadPool() {
    stop();
}

} // namespace uuchat::chat
