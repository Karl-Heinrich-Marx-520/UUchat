#include "NodeLease.h"

#include <boost/asio/post.hpp>
#include <spdlog/spdlog.h>
#include <future>
#include <utility>

namespace uuchat::chat {

// 实例 ID 自己持有副本；任务不借用 Server，也不接触网络连接索引。
NodeLease::NodeLease(std::string status_address, std::string instance_id,
                     std::string host, std::uint16_t port)
    : node_{std::move(instance_id), std::move(host), port},
      client_(std::move(status_address)) {}

// join 先于 timer、client 释放，取消回调中的 this 始终有效。
NodeLease::~NodeLease() {
    stop();
    worker_.join();
}

// 首次 RPC 在独立 worker 执行，promise 把启动成功或异常送回 main。
void NodeLease::start() {
    std::promise<void> ready;
    auto result = ready.get_future();
    boost::asio::post(worker_, [this, ready = std::move(ready)]() mutable {
        try {
            // 即使响应丢失也可能已登记，启动失败析构时仍需尝试精确注销。
            client_.renew(node_);
            wait_for_renewal();
            spdlog::info("Chat node registered; instance_id={}; renewal={}s",
                         node_.instance_id, kRenewInterval.count());
            ready.set_value();
        } catch (...) {
            ready.set_exception(std::current_exception());
        }
    });
    result.get();
}

// 单个 worker 上先停 timer 再注销，后续取消回调不能重新登记节点。
void NodeLease::stop() {
    boost::asio::post(worker_, [this] {
        if (stopping_) return;
        stopping_ = true;
        timer_.cancel();
        try {
            client_.remove(node_.instance_id);
            spdlog::info("Chat node unregistered; instance_id={}", node_.instance_id);
        } catch (const std::exception& error) {
            spdlog::warn("Chat node removal failed; lease will expire; instance_id={}: {}",
                         node_.instance_id, error.what());
        }
    });
}

// timer 与同步 RPC 均在本 worker，慢请求不会重叠，也不会阻塞 Session I/O。
void NodeLease::wait_for_renewal() {
    timer_.expires_after(kRenewInterval);
    timer_.async_wait([this](const boost::system::error_code& error) {
        if (error == boost::asio::error::operation_aborted || stopping_) return;
        if (error) throw boost::system::system_error(error);
        try {
            client_.renew(node_);
            spdlog::debug("Chat node renewed; instance_id={}", node_.instance_id);
        } catch (const std::exception& failure) {
            spdlog::warn("Chat node renewal failed; retry next interval; instance_id={}: {}",
                         node_.instance_id, failure.what());
        }
        wait_for_renewal();
    });
}

} // namespace uuchat::chat
