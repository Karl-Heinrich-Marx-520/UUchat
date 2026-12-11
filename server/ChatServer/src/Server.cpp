#include "Server.h"

#include "Session.h"
#include "MessageRelay.h"
#include "NodeLease.h"

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>
#include <boost/system/system_error.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <chrono>
#include <unordered_set>
#include <utility>

namespace uuchat::chat {

namespace asio = boost::asio;
using tcp = asio::ip::tcp;

// endpoint 构造方式直接完成 open、bind 和 listen；关闭默认地址复用，明确报告端口占用。
Server::Server(asio::io_context& io_context, unsigned short port, LogicRouter& logic_router,
               std::string status_address)
    : strand_(asio::make_strand(io_context)),
      acceptor_(io_context, tcp::endpoint(asio::ip::address_v4::loopback(), port), false),
      presence_timer_(strand_),
      logic_router_(logic_router),
      relay_(std::make_unique<MessageRelay>([this](business::PendingDelivery delivery) {
          deliver_message(std::move(delivery));
      })),
      session_lease_(std::make_unique<SessionLease>(status_address, relay_->instance_id())),
      node_lease_(std::make_unique<NodeLease>(status_address, relay_->instance_id(),
          acceptor_.local_endpoint().address().to_string(), acceptor_.local_endpoint().port())) {
    // 监听器、业务资源和 Redis 消息订阅准备好后才登记节点；失败终止启动。
    node_lease_->start();
    spdlog::info("ChatServer instance_id={}; session directory={}; renewal={}s",
                 relay_->instance_id(), status_address, SessionLease::kRenewInterval.count());
}

// 补交节点停止并关闭订阅线程；成员析构 join 节点和位置 worker 后才释放索引。
Server::~Server() {
    node_lease_->stop();
    relay_->stop();
}

// 进入 Server strand 后才发起 accept；main 在 run() 前调用本入口一次。
void Server::start() {
    asio::dispatch(strand_, [this] {
        accept_next();
        wait_for_presence_poll();
    });
}

// Server strand 内完成遍历；Session 的关闭进入各自 strand，注销任务随后排队。
void Server::stop() {
    node_lease_->stop();
    relay_->stop();
    asio::dispatch(strand_, [this] {
        acceptor_.close();
        presence_timer_.cancel();
        for (const auto& entry : sessions_) {
            entry.second->stop();
        }
    });
}

// 先投递本机，再按目录中的实例位置定向发布；接收端只执行本地投递。
void Server::route_delivery(business::PendingDelivery delivery) {
    deliver_message(delivery);
    session_lease_->find(delivery.recipient_id,
        [this, delivery = std::move(delivery)](OnlineSessionLocations locations) mutable {
            if (!locations) {
                spdlog::warn("Delivery target lookup failed; recipient_id={}",
                             delivery.recipient_id);
                return;
            }
            std::unordered_set<std::string> target_instances;
            for (const auto& location : *locations) {
                if (location.instance_id != relay_->instance_id()) {
                    target_instances.emplace(location.instance_id);
                }
            }
            for (const auto& instance_id : target_instances) {
                relay_->publish_to(instance_id, delivery);
            }
        });
}

// 请求与注销先在 Server strand 排序，再交给单线程登记器；回程不复活已注销连接。
void Server::register_online_session(std::int64_t user_id, std::string session_id,
                                     std::function<void(bool)> on_registered) {
    asio::post(strand_,
        [this, user_id, session_id = std::move(session_id),
         on_registered = std::move(on_registered)]() mutable {
            // 第 1 步：本地已注销或服务已停止时，不再创建目录位置。
            if (!sessions_.contains(session_id) || !acceptor_.is_open()) {
                on_registered(false);
                return;
            }
            // 第 2 步：提交目录 RPC 登记；guard 保活网络上下文直到结果回程。
            session_lease_->add(user_id, session_id,
                [this, user_id, session_id, on_registered = std::move(on_registered),
                 work = asio::make_work_guard(strand_.get_inner_executor())](bool added) mutable {
                    asio::post(strand_,
                        [this, user_id, session_id, added,
                         on_registered = std::move(on_registered), work = std::move(work)] {
                            // 第 3 步：重新检查等待期间的注销与停服，失败时清理远端成员。
                            if (!added || !sessions_.contains(session_id) || !acceptor_.is_open()) {
                                // 包含命令成功但响应丢失的情况；只清理这条连接。
                                session_lease_->remove(user_id, session_id);
                                on_registered(false);
                                return;
                            }
                            // 第 4 步：建立本地索引后才允许 Session 回认证成功。
                            online_sessions_.emplace(user_id, session_id);
                            spdlog::info("Online session registered; user_id={}; session_id={}; "
                                         "connections_for_user={}",
                                         user_id, session_id, online_sessions_.count(user_id));
                            on_registered(true);
                        });
                });
        });
}

// 查询只读取 StatusServer 租约，不用本地在线索引补出结果，也不产生状态推送。
void Server::find_online_sessions(std::int64_t user_id,
                                  std::function<void(OnlineSessionLocations)> on_found) {
    session_lease_->find(user_id,
        [this, on_found = std::move(on_found),
         work = asio::make_work_guard(strand_.get_inner_executor())](OnlineSessionLocations result) mutable {
            asio::post(strand_,
                [on_found = std::move(on_found), result = std::move(result),
                 work = std::move(work)]() mutable { on_found(std::move(result)); });
        });
}

// 先移除订阅，再注销目录位置与本地账号索引；在线状态统一由目录查询决定。
void Server::remove_session(std::string session_id, std::optional<std::int64_t> user_id) {
    asio::post(strand_, [this, session_id = std::move(session_id), user_id] {
        remove_presence_subscription(session_id);
        if (user_id) {
            session_lease_->remove(*user_id, session_id);
            const auto [first, last] = online_sessions_.equal_range(*user_id);
            const auto registered = std::find_if(first, last, [&session_id](const auto& entry) {
                return entry.second == session_id;
            });
            if (registered != last) {
                online_sessions_.erase(registered);
            }
            const auto remaining = online_sessions_.count(*user_id);
            spdlog::info("Online session removed; user_id={}; session_id={}; "
                         "connections_for_user={}",
                         *user_id, session_id, remaining);
        }
        sessions_.erase(session_id);
        spdlog::debug("Session removed; session_id={}; active={}",
                      session_id, sessions_.size());
    });
}

// 值捕获保活通知数据；两个索引同属 Server strand，在线 UUID 必然对应所有权表中的 Session。
void Server::deliver_message(business::PendingDelivery delivery) {
    asio::post(strand_, [this, delivery = std::move(delivery)] {
        const auto [first, last] = online_sessions_.equal_range(delivery.recipient_id);
        for (auto entry = first; entry != last; ++entry) {
            // 每条连接取得自己的帧副本，由 Session 入口继续投到接收方 strand。
            sessions_.at(entry->second)->deliver(delivery.notification);
        }
    });
}

// 先移除旧订阅，异步读取目录，再建立新订阅；普通请求在 Session 内仍顺序等待。
void Server::watch_peer_status(std::string session_id, std::int64_t peer_id,
                               std::function<void(std::optional<bool>)> on_watched) {
    asio::post(strand_,
        [this, session_id = std::move(session_id), peer_id,
         on_watched = std::move(on_watched)]() mutable {
            // 第 1 步：取消或停止不访问目录；0 仍返回 false，沿用原取消协议。
            remove_presence_subscription(session_id);
            if (peer_id == 0 || !sessions_.contains(session_id) || !acceptor_.is_open()) {
                on_watched(false);
                return;
            }

            // 第 2 步：初次查询和轮询共用登记 worker；结果均按提交顺序回到 Server strand。
            find_online_sessions(peer_id,
                [this, session_id, peer_id, on_watched = std::move(on_watched)](OnlineSessionLocations locations) {
                    if (!sessions_.contains(session_id) || !acceptor_.is_open()) {
                        on_watched(std::nullopt);
                        return;
                    }
                    const auto online = locations ? std::optional<bool>(!locations->empty()) : std::nullopt;
                    // 第 3 步：先更新已有订阅者，再登记新订阅；新连接先收到自己的快照。
                    notify_peer_presence(peer_id, online);
                    presence_subscribers_.emplace(peer_id, session_id);
                    subscribed_peer_by_session_.emplace(session_id, peer_id);
                    peer_presence_[peer_id] = online;
                    on_watched(online);
                });
        });
}

// 通过反向索引精确找到目标范围，避免遍历所有 Session 的订阅记录。
void Server::remove_presence_subscription(const std::string& session_id) {
    const auto subscription = subscribed_peer_by_session_.find(session_id);
    if (subscription == subscribed_peer_by_session_.end()) {
        return;
    }
    const auto [first, last] = presence_subscribers_.equal_range(subscription->second);
    const auto watcher = std::find_if(first, last, [&session_id](const auto& entry) {
        return entry.second == session_id;
    });
    if (watcher != last) {
        presence_subscribers_.erase(watcher);
    }
    if (!presence_subscribers_.contains(subscription->second)) {
        peer_presence_.erase(subscription->second);
    }
    subscribed_peer_by_session_.erase(subscription);
}

// 每用户只比较一份结果；查询失败用 null 推送未知，不伪装为离线。
void Server::notify_peer_presence(std::int64_t peer_id, std::optional<bool> online) {
    const auto [first, last] = presence_subscribers_.equal_range(peer_id);
    if (first == last) {
        return;
    }
    auto& previous = peer_presence_.at(peer_id);
    if (previous == online) return;
    previous = online;
    const protocol::Frame notification{
        protocol::kPeerPresenceChanged,
        nlohmann::json{{"peer_id", peer_id},
                       {"online", online ? nlohmann::json(*online) : nlohmann::json(nullptr)}}.dump(),
    };
    for (auto entry = first; entry != last; ++entry) {
        sessions_.at(entry->second)->deliver(notification);
    }
}

// 一个 timer 服务全部订阅者；本轮所有查询返回后才开始下一次 5 秒等待。
void Server::wait_for_presence_poll() {
    presence_timer_.expires_after(std::chrono::seconds(5));
    presence_timer_.async_wait([this](boost::system::error_code error) {
        if (error == asio::error::operation_aborted || !acceptor_.is_open()) return;
        if (error) throw boost::system::system_error(error);

        pending_presence_queries_ = peer_presence_.size();
        if (pending_presence_queries_ == 0) {
            wait_for_presence_poll();
            return;
        }
        // 按用户而非 Session 查询；期间取消订阅由 notify 的现有索引检查处理。
        for (const auto& [peer_id, previous] : peer_presence_) {
            find_online_sessions(peer_id, [this, peer_id](OnlineSessionLocations locations) {
                if (acceptor_.is_open()) {
                    notify_peer_presence(peer_id,
                        locations ? std::optional<bool>(!locations->empty()) : std::nullopt);
                }
                if (--pending_presence_queries_ == 0 && acceptor_.is_open()) {
                    wait_for_presence_poll();
                }
            });
        }
    });
}

// 在 Server strand 内发起 accept 并绑定完成回调；main 保证 this 活到 run() 返回。
void Server::accept_next() {
    acceptor_.async_accept(
        asio::bind_executor(strand_,
            [this](boost::system::error_code error, tcp::socket socket) {
                // 第 1 步：停止后不再登记 accept，即使成功结果已排队也直接释放 socket。
                if (!acceptor_.is_open()) {
                    return;
                }

                // 第 2 步：未主动停止却发生 accept 错误，交给 main 记录并结束程序。
                if (error) {
                    throw boost::system::system_error(error);
                }

                // 第 3 步：复用生成器创建 ID，与 socket 一起移给会话，登记后启动读取。
                const auto peer = socket.remote_endpoint();
                spdlog::info("Accepted TCP connection from {}:{}.",
                             peer.address().to_string(), peer.port());
                auto id = boost::uuids::to_string(session_id_generator_());
                auto session = std::make_shared<Session>(
                    std::move(socket), *this, logic_router_, std::move(id));
                sessions_.emplace(session->id(), session);
                spdlog::info("Session registered; session_id={}; active={}",
                             session->id(), sessions_.size());
                session->start();

                // 第 4 步：本连接的读取与下一条连接的 accept 同时等待，各自处理完成回调。
                accept_next();
            }));
}

} // namespace uuchat::chat
