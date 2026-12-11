#pragma once

#include "StatusClient.h"

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>
#include <chrono>
#include <cstdint>
#include <string>

namespace uuchat::chat {

namespace rpc = uuchat::rpc;

// 单线程独占节点 RPC 与 timer；与 Session 位置登记和业务逻辑池相互独立。
class NodeLease final {
public:
    static constexpr auto kRenewInterval = std::chrono::seconds(5);

    // 只保存身份和 RPC 客户端；构造完成后调用 start 一次。
    NodeLease(std::string status_address, std::string instance_id,
              std::string host, std::uint16_t port);
    // 先提交停止再 join；调用方不得从本对象的 worker 析构它。
    ~NodeLease();
    NodeLease(const NodeLease&) = delete;
    NodeLease& operator=(const NodeLease&) = delete;

    // 启动线程提交首次登记并等待结果；失败抛回启动流程，不挂续租 timer。
    void start();
    // 可跨线程重复调用，只提交停止请求；注销与在途续租在 worker 中排序。
    void stop();

private:
    // 每轮 RPC 完成后再等待 5 秒；失败记录日志，下轮恢复登记。
    void wait_for_renewal();

    rpc::ChatNode node_;
    boost::asio::thread_pool worker_{1};
    boost::asio::steady_timer timer_{worker_};
    rpc::StatusClient client_;
    // 只在 worker 访问，无需原子变量。
    bool stopping_ = false;
};

} // namespace uuchat::chat
