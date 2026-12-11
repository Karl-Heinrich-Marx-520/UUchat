#pragma once

#include "SessionClient.h"

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace uuchat::chat {

// nullopt 表示目录查询失败；空 vector 才表示查询时没有有效租约。
using OnlineSessionLocations = std::optional<std::vector<uuchat::rpc::SessionLocation>>;

// 独立单线程拥有 RPC 客户端、续租 timer 和本机登记清单，不访问 Server 索引。
class SessionLease final {
public:
    static constexpr auto kRenewInterval = std::chrono::seconds(5);

    // 与 NodeLease 使用同一目录地址，与 MessageRelay 共用实例 ID；不预发空查询。
    SessionLease(std::string status_address, std::string instance_id);
    // 停止续租、尽力注销剩余位置并等待 worker；外部须先停止提交新任务。
    ~SessionLease();
    SessionLease(const SessionLease&) = delete;
    SessionLease& operator=(const SessionLease&) = delete;

    // 可跨线程调用；登记完成回调在 worker 执行，不能直接访问 Session。
    void add(std::int64_t user_id, std::string session_id,
             std::function<void(bool)> on_added);
    // 按实例和 Session 精确删除；先移出本地清单，失败时由租约收尾。
    void remove(std::int64_t user_id, std::string session_id);
    // 查询有效位置；回调在 worker 执行，查询失败不会伪装成离线。
    void find(std::int64_t user_id, std::function<void(OnlineSessionLocations)> on_found);

private:
    // 每轮完成后再等 5 秒；续租失败保留清单，下轮重试。
    void wait_for_renewal();

    std::string instance_id_;
    boost::asio::thread_pool worker_{1};
    boost::asio::steady_timer timer_{worker_};
    uuchat::rpc::SessionClient client_;
    // 仅 worker 访问；注销与续租同序，删除后旧快照不会重新创建位置。
    std::unordered_map<std::string, std::int64_t> local_sessions_;
    bool stopping_ = false;
};

} // namespace uuchat::chat
