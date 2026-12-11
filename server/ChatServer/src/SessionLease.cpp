#include "SessionLease.h"

#include <boost/asio/post.hpp>
#include <spdlog/spdlog.h>

#include <exception>
#include <utility>

namespace uuchat::chat {

// 客户端不发网络请求；节点首次登记另由 NodeLease 检查，随后按需登记连接。
SessionLease::SessionLease(std::string status_address, std::string instance_id)
    : instance_id_(std::move(instance_id)), client_(std::move(status_address)) {
    boost::asio::post(worker_, [this] { wait_for_renewal(); });
}

// 取消回调仍会执行；stopping_ 阻止重挂，join 先于 client 和 timer 释放。
SessionLease::~SessionLease() {
    boost::asio::post(worker_, [this] {
        stopping_ = true;
        timer_.cancel();
        try {
            for (const auto& [session_id, user_id] : local_sessions_) {
                client_.remove(user_id, {instance_id_, session_id});
            }
        } catch (const std::exception& error) {
            spdlog::warn("Session lease shutdown cleanup failed; leases will expire: {}",
                         error.what());
        }
    });
    worker_.join();
}

// 目录确认写入后才加入续租清单；失败由 Server 决定认证响应并补交注销。
void SessionLease::add(std::int64_t user_id, std::string session_id,
                       std::function<void(bool)> on_added) {
    boost::asio::post(worker_,
        [this, user_id, session_id = std::move(session_id),
         on_added = std::move(on_added)] {
            bool added = false;
            try {
                client_.renew(user_id, {instance_id_, session_id});
                local_sessions_.emplace(session_id, user_id);
                added = true;
            } catch (const std::exception& error) {
                spdlog::warn("Session lease registration failed; session_id={}: {}",
                             session_id, error.what());
            }
            on_added(added);
        });
}

// 即使 RPC 失败也不再续租已关闭连接；其他连接的记录保持不变。
void SessionLease::remove(std::int64_t user_id, std::string session_id) {
    boost::asio::post(worker_, [this, user_id, session_id = std::move(session_id)] {
        local_sessions_.erase(session_id);
        try {
            client_.remove(user_id, {instance_id_, session_id});
        } catch (const std::exception& error) {
            spdlog::warn("Session lease removal failed; session_id={}; lease will expire: {}",
                         session_id, error.what());
        }
    });
}

// 成功空集合表示离线，异常保留空 optional；结果交给 Server strand 处理。
void SessionLease::find(std::int64_t user_id,
                        std::function<void(OnlineSessionLocations)> on_found) {
    boost::asio::post(worker_, [this, user_id, on_found = std::move(on_found)] {
        OnlineSessionLocations locations;
        try {
            locations = client_.find(user_id);
        } catch (const std::exception& error) {
            spdlog::warn("Session lease lookup failed; user_id={}: {}", user_id, error.what());
        }
        on_found(std::move(locations));
    });
}

// timer 和 RPC 同属一个 worker；注销处理完成后下一轮不可能再续该连接。
void SessionLease::wait_for_renewal() {
    timer_.expires_after(kRenewInterval);
    timer_.async_wait([this](const boost::system::error_code& error) {
        if (error == boost::asio::error::operation_aborted || stopping_) return;
        if (error) throw boost::system::system_error(error);
        try {
            for (const auto& [session_id, user_id] : local_sessions_) {
                client_.renew(user_id, {instance_id_, session_id});
            }
        } catch (const std::exception& failure) {
            spdlog::warn("Session lease renewal failed; retry next interval: {}", failure.what());
        }
        wait_for_renewal();
    });
}

} // namespace uuchat::chat
