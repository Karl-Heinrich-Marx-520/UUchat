#pragma once

#include "MessageDispatcher.h"
#include "SessionLease.h"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/uuid/random_generator.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace uuchat::chat {

class Session;
class LogicRouter;
class MessageRelay;
class NodeLease;

// 监听和会话表操作统一进入 Server strand；main 保证对象活到任务收尾。
class Server final {
public:
    // 绑定回环地址、准备目录客户端并完成节点登记；main 保证 Router 活到业务收尾。
    Server(boost::asio::io_context& io_context, unsigned short port,
           LogicRouter& logic_router, std::string status_address = "127.0.0.1:50052");
    ~Server();

    // 构造完成后调用 1 次，通过 Server strand 登记第一个异步 accept。
    void start();

    // 停止续租并异步注销，通过 Server strand 关闭监听器和会话；返回不代表收尾完成。
    void stop();

    // 目录 RPC 登记完成后在 Server strand 建立本地索引；回调报告是否仍能完成认证。
    void register_online_session(std::int64_t user_id, std::string session_id,
                                 std::function<void(bool)> on_registered);

    // 异步查询跨服务有效位置；完成回调在 Server strand，失败与离线分别返回。
    void find_online_sessions(std::int64_t user_id,
                              std::function<void(OnlineSessionLocations)> on_found);

    // 会话停止时移除在线索引、状态订阅与所有权表；未认证连接没有 user_id。
    void remove_session(std::string session_id, std::optional<std::int64_t> user_id);

    // 可跨线程提交通知；Server strand 只向本服务中该用户的全部在线 Session 投递。
    void deliver_message(business::PendingDelivery delivery);

    // 业务线程统一投递本地通知，并原样发布给其他 ChatServer。
    void route_delivery(business::PendingDelivery delivery);

    // 查询跨服务租约后建立订阅并返回快照；nullopt 为未知，peer_id 为 0 时取消。
    void watch_peer_status(std::string session_id, std::int64_t peer_id,
                           std::function<void(std::optional<bool>)> on_watched);

private:
    // 仅在 Server strand 内调用；保持一个待完成 accept，完成后登记并启动 Session。
    void accept_next();

    // Server strand 内比较上次结果，仅在在线、离线或未知发生变化时通知订阅者。
    void notify_peer_presence(std::int64_t peer_id, std::optional<bool> online);
    // 每轮查询完成后等待 5 秒再查；timer 与结果处理都在 Server strand。
    void wait_for_presence_poll();
    // Server strand 内按连接 UUID 移除唯一订阅；注销和改订阅共用此路径。
    void remove_presence_subscription(const std::string& session_id);

    boost::asio::strand<boost::asio::io_context::executor_type> strand_;
    boost::asio::ip::tcp::acceptor acceptor_;
    boost::asio::steady_timer presence_timer_;
    // main 拥有 Router；Server 转借给每条 Session，不复制连接或创建业务资源。
    LogicRouter& logic_router_;
    // 随 Server 初始化一次；仅由 Server strand 内的 accept 回调复用随机状态。
    boost::uuids::random_generator session_id_generator_;
    // 仅在 Server strand 内访问；键保存 ID 副本，值中的 shared_ptr 保活 Session。
    std::unordered_map<std::string, std::shared_ptr<Session>> sessions_;
    // 仅在 Server strand 内访问；允许同一用户拥有多条已认证连接。
    std::unordered_multimap<std::int64_t, std::string> online_sessions_;
    // 每条连接至多订阅一个对方；Server strand 按目标用户查找通知接收者。
    std::unordered_multimap<std::int64_t, std::string> presence_subscribers_;
    // 按 UUID 定位旧目标，供取消、替换和注销使用；两张订阅索引同属 Server strand。
    std::unordered_map<std::string, std::int64_t> subscribed_peer_by_session_;
    // 每个被订阅用户只保留一个最近结果；末条订阅移除时一并清理。
    std::unordered_map<std::int64_t, std::optional<bool>> peer_presence_;
    // 当前轮尚未返回的查询数；归零才重挂 timer，避免目录慢时叠加轮次。
    std::size_t pending_presence_queries_ = 0;
    // relay 在线程退出后销毁；其回调只提交到本 Server 的 strand。
    std::unique_ptr<MessageRelay> relay_;
    // 独占登记 worker、RPC 客户端和 timer；先于本地索引析构，join 后不再提交回调。
    std::unique_ptr<SessionLease> session_lease_;
    // 最后构造，先于其他资源析构；独立 worker 在退出时注销并 join。
    std::unique_ptr<NodeLease> node_lease_;
};

} // namespace uuchat::chat
