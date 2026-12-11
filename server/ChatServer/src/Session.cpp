#include "Session.h"

#include "LogicRouter.h"
#include "Server.h"

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>

#include <cassert>
#include <fmt/std.h>
#include <limits>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <string>
#include <utility>

namespace uuchat::chat {

namespace {
constexpr auto kIdleTimeout = std::chrono::seconds(45);
}

// 接管 socket 和传入的 ID；关闭后仍保留 ID 与远端地址供生命周期日志使用。
Session::Session(boost::asio::ip::tcp::socket socket, Server& server,
                 LogicRouter& logic_router, std::string id)
    : socket_(std::move(socket)), strand_(boost::asio::make_strand(socket_.get_executor())),
      idle_timer_(strand_),
      server_(server), logic_router_(logic_router),
      peer_(socket_.remote_endpoint()),
      id_(std::move(id)) {
    spdlog::debug("Session created; peer={}:{}; session_id={}",
                  peer_.address().to_string(), peer_.port(), id_);
}

// 注销不等于立即析构；网络或业务返回任务持有的最后一个 self 释放后才执行。
Session::~Session() {
    spdlog::debug("Session destroyed; peer={}:{}; session_id={}",
                  peer_.address().to_string(), peer_.port(), id_);
}

// 返回只读 ID，不复制字符串；调用方不能修改 Session 的登记标识。
const std::string& Session::id() const noexcept {
    return id_;
}

// 先取得 self 再进入 strand；dispatch 允许在满足执行条件时直接启动读取。
void Session::start() {
    boost::asio::dispatch(strand_, [self = shared_from_this()] {
        self->last_activity_ = std::chrono::steady_clock::now();
        self->wait_for_idle_timeout();
        self->read_next();
    });
}

// 在 strand 内幂等关闭、清空待处理/待发队列并提交一次注销；在途任务自行收尾。
void Session::stop() {
    boost::asio::dispatch(strand_, [self = shared_from_this()] {
        if (self->stopped_) {
            return;
        }
        self->stopped_ = true;
        spdlog::debug("Session stopping; session_id={}; queued_frames={}; writing={}",
                      self->id_, self->send_queue_.size(), self->writing_);
        self->idle_timer_.cancel();
        self->socket_.close();
        while (!self->request_queue_.empty()) {
            self->request_queue_.pop();
        }
        while (!self->send_queue_.empty()) {
            self->send_queue_.pop();
        }
        self->server_.remove_session(self->id_, self->user_id_);
    });
}

// 每次只保持一个等待；有活动时不取消重挂，到期再依据最新时间计算剩余等待。
void Session::wait_for_idle_timeout() {
    idle_timer_.expires_at(last_activity_ + kIdleTimeout);
    idle_timer_.async_wait([self = shared_from_this()](const boost::system::error_code& error) {
        if (error == boost::asio::error::operation_aborted || self->stopped_) {
            return;
        }
        if (error) {
            throw boost::system::system_error(error);
        }
        if (std::chrono::steady_clock::now() - self->last_activity_ >= kIdleTimeout) {
            spdlog::info("Session idle timeout; session_id={}", self->id_);
            self->stop();
            return;
        }
        self->wait_for_idle_timeout();
    });
}

// 心跳不包含业务身份；未认证明确拒绝，非法 JSON 作为单连接协议错误结束。
void Session::handle_heartbeat(const protocol::Frame& request) {
    if (!user_id_) {
        send(business::kErrorResponse, nlohmann::json{
            {"error", static_cast<int>(business::ErrorCode::authentication_required)},
            {"msg", "authentication required"}, {"request_id", request.id},
        }.dump());
        return;
    }
    const auto body = nlohmann::json::parse(request.body, nullptr, false);
    if (!body.is_object()) {
        throw protocol::ProtocolError("heartbeat body must be a JSON object");
    }
    send(protocol::kHeartbeatResponse, R"({"error":0,"msg":"ok"})");
}

// 与业务共用队列顺序；目录查询返回后建立订阅，0 取消，null 表示状态未知。
void Session::handle_query_online(const protocol::Frame& request) {
    const auto input = nlohmann::json::parse(request.body, nullptr, false);
    std::optional<business::ErrorCode> error;
    std::string message;
    if (!user_id_) {
        error = business::ErrorCode::authentication_required;
        message = "authentication required";
    } else if (input.is_discarded()) {
        error = business::ErrorCode::invalid_json;
        message = "invalid json";
    } else if (!input.is_object() || !input.contains("peer_id")
               || !input["peer_id"].is_number_integer() || input["peer_id"] < 0
               || input["peer_id"] > std::numeric_limits<std::int64_t>::max()) {
        error = business::ErrorCode::invalid_payload;
        message = "nonnegative int64 peer_id required; 0 cancels subscription";
    }
    if (error) {
        send(business::kErrorResponse, nlohmann::json{
            {"error", static_cast<int>(*error)}, {"msg", message}, {"request_id", request.id},
        }.dump());
        processing_ = false;
        dispatch_next();
        return;
    }

    const auto peer_id = input["peer_id"].get<std::int64_t>();
    const auto executor = strand_;
    // 与业务往返一样保活底层 I/O；回调不在 Server strand 读取 Session 状态。
    server_.watch_peer_status(id_, peer_id,
        [self = shared_from_this(), executor, peer_id,
         work = boost::asio::make_work_guard(executor.get_inner_executor())](std::optional<bool> online) mutable {
            boost::asio::post(executor,
                [self = std::move(self), peer_id, online, work = std::move(work)] {
                    self->processing_ = false;
                    if (self->stopped_) return;
                    self->send(protocol::kQueryOnlineResponse, nlohmann::json{
                        {"error", 0}, {"msg", "ok"}, {"peer_id", peer_id},
                        {"online", online ? nlohmann::json(*online) : nlohmann::json(nullptr)},
                    }.dump());
                    self->dispatch_next();
                });
        });
}

// 从 Server strand 切回接收方 strand；self 和帧一直保留到提交发送或丢弃通知。
void Session::deliver(protocol::Frame notification) {
    boost::asio::post(strand_,
        [self = shared_from_this(), notification = std::move(notification)] {
            if (self->stopped_) {
                return;
            }
            self->send(notification.id, notification.body);
        });
}

// 在 strand 内建立尾部接收区，读回调也绑定到此 strand；回调前不得扩容或切帧。
void Session::read_next() {
    const auto writable = decoder_.prepare(1024);
    socket_.async_read_some(
        boost::asio::buffer(writable.data(), writable.size()),
        boost::asio::bind_executor(strand_,
            [self = shared_from_this()](const boost::system::error_code& error, std::size_t bytes) {
                self->handle_read(error, bytes);
            }));
}

// 本函数由 strand 串行执行；正常收数续挂读取，终止路径不再续挂。
void Session::handle_read(const boost::system::error_code& error, std::size_t bytes) {
    // 第 1 步：内核已不再使用尾部，先提交实际长度；EOF/取消的零字节也须提交。
    decoder_.commit(bytes);
    if (bytes > 0 && !stopped_) {
        received_bytes_ += bytes;
        spdlog::debug("Received bytes; session_id={}; bytes={}; total={}",
                      id_, bytes, received_bytes_);

        // 第 2 步：完整帧更新活动；心跳直接回应，业务按顺序排队，半帧留在解码器。
        try {
            while (auto frame = decoder_.try_pop()) {
                spdlog::debug("Decoded frame; session_id={}; id={}; body_bytes={}",
                              id_, frame->id, frame->body.size());
                // 完整 ILV 帧证明客户端仍在发送；零散半帧字节不延长连接寿命。
                last_activity_ = std::chrono::steady_clock::now();
                if (frame->id == protocol::kHeartbeatRequest) {
                    handle_heartbeat(*frame);
                } else {
                    dispatch(std::move(*frame));
                }
            }
            spdlog::debug("Decoder pending; session_id={}; bytes={}",
                          id_, decoder_.buffered_bytes());
        } catch (const protocol::ProtocolError& protocol_error) {
            // 非法协议是单连接终止边界；由 stop 统一关闭并提交注销。
            spdlog::warn("Protocol error; session_id={}; reason={}", id_, protocol_error.what());
            stop();
            return;
        }
    }

    // 第 3 步：对端关闭、读错误或服务器主动关闭都进入 stop；已停止时不重复注销。
    // 停止时可能已有成功读结果排队，停止标志也必须阻止再次发起读取。
    if (error || stopped_) {
        if (!stopped_ && error && error != boost::asio::error::eof
            && error != boost::asio::error::operation_aborted) {
            spdlog::error("Read failed; session_id={}; reason={}", id_, error.message());
        }
        spdlog::info("Session ended; session_id={}; reason={}; pending_bytes={}",
                     id_, stopped_ ? "session stopped" : error.message(),
                     decoder_.buffered_bytes());
        stop();
        return;
    }

    // 第 4 步：完成本批切帧后，才能为下一次读取扩展尾部，保留未完整的前缀。
    read_next();
}

// 读取不等待业务完成；同一连接的后续完整帧先排队，不能提前读取旧身份提交。
void Session::dispatch(protocol::Frame request) {
    request_queue_.push(std::move(request));
    if (!processing_) {
        dispatch_next();
    }
}

// 两次 post 完成业务往返；逻辑任务转交投递动作，认证响应等 Server strand 登记完成。
void Session::dispatch_next() {
    assert(!processing_);
    if (request_queue_.empty()) {
        return;
    }

    // 第 1 步：仅取队首并标记在途；复制的是上一条结果已经应用后的身份。
    auto request = std::move(request_queue_.front());
    request_queue_.pop();
    processing_ = true;
    if (request.id == protocol::kQueryOnlineRequest) {
        handle_query_online(request);
        return;
    }
    const auto user_id = user_id_;
    const auto executor = strand_;
    auto& logic = logic_router_.next();
    spdlog::debug("Logic submitted; session_id={}; id={}", id_, request.id);
    // guard 保活底层 I/O 执行器；响应调度仍由外层 strand 负责。
    boost::asio::post(logic.executor(),
        [self = shared_from_this(), request = std::move(request), user_id, executor,
         &logic, &server = server_,
         work = boost::asio::make_work_guard(executor.get_inner_executor())]() mutable {
            // 第 2 步：在选中的 Context strand 内使用本组存储，不读取或修改 Session。
            const auto logic_thread = std::this_thread::get_id();
            auto result = logic.dispatch(request, user_id);

            // 保存后的投递不依赖发送方仍在线；这里只调用异步入口，不访问 Server 的索引。
            for (auto& delivery : result.deliveries) {
                server.route_delivery(std::move(delivery));
            }
            result.deliveries.clear();

            // 第 3 步：把 self、结果和 guard 一起投回 Session strand，再访问连接状态。
            boost::asio::post(executor,
                [self = std::move(self), result = std::move(result),
                 work = std::move(work), logic_thread]() mutable {
                    // 保存后的投递已交给 Server；发送方停止时只丢弃自身响应，不再次注销。
                    if (self->stopped_) {
                        self->processing_ = false;
                        spdlog::debug("Response discarded after stop; session_id={}", self->id_);
                        return;
                    }
                    // 第 4 步：成功时先绑定身份；失败结果没有用户 ID，不改变原状态。
                    if (result.authenticated_user_id) {
                        self->user_id_ = result.authenticated_user_id;
                        spdlog::info("Token verified; online registration pending; session_id={}; user_id={}",
                                     self->id_, *self->user_id_);
                        // 目录租约与本地索引均建立后才回成功；登记往返期间允许连接正常停止。
                        auto& server = self->server_;
                        const auto user_id = *self->user_id_;
                        const auto session_id = self->id_;
                        server.register_online_session(user_id, session_id,
                            [self, response = std::move(result.response)](bool registered) mutable {
                                boost::asio::post(self->strand_,
                                    [self, registered, response = std::move(response)] {
                                        self->processing_ = false;
                                        if (self->stopped_) return;
                                        if (!registered) {
                                            self->user_id_.reset();
                                            self->send(business::kErrorResponse, nlohmann::json{
                                                {"error", static_cast<int>(business::ErrorCode::authentication_unavailable)},
                                                {"msg", "online registration unavailable"},
                                                {"request_id", business::kAuthenticateRequest},
                                            }.dump());
                                        } else {
                                            self->send(response.id, response.body);
                                        }
                                        self->dispatch_next();
                                    });
                            });
                        return;
                    }
                    self->processing_ = false;
                    spdlog::debug("Response returned to I/O; session_id={}; id={}; "
                                  "logic_thread={}",
                                  self->id_, result.response.id, logic_thread);
                    // 第 5 步：先把本次响应入发送队列，再提交下一条请求。
                    self->send(result.response.id, result.response.body);
                    self->dispatch_next();
                    // 本任务释放时 guard 结束；socket 或其他任务继续保持所需工作。
                });
        });
}

// 在 strand 内编码并排队；队列拥有发送内存，局部响应可在返回后销毁。
void Session::send(protocol::MessageId id, std::string_view body) {
    send_queue_.push(protocol::encode_frame(id, body));
    spdlog::debug("Response queued; session_id={}; id={}; waiting={}",
                  id_, id, send_queue_.size());
    if (!writing_) {
        write_next();
    }
}

// strand 保护状态，队列控制在途写数量；准备 buffer 必须先于移动帧的所有权。
void Session::write_next() {
    assert(!writing_);
    if (send_queue_.empty()) {
        return;
    }

    // 第 1 步：帧从待发队列移出，由当前写回调独占直到操作完成。
    auto frame = std::make_unique<std::vector<char>>(std::move(send_queue_.front()));
    send_queue_.pop();
    const auto payload = boost::asio::buffer(*frame);
    writing_ = true;
    spdlog::debug("Write started; session_id={}; frame_bytes={}", id_, frame->size());

    // 第 2 步：绑定 strand 也约束 async_write 的中间回调；完成后才续发下一帧。
    boost::asio::async_write(
        socket_, payload,
        boost::asio::bind_executor(strand_,
            [self = shared_from_this(), frame = std::move(frame)](
                const boost::system::error_code& error, std::size_t bytes) {
                self->writing_ = false;
                spdlog::debug("Write ended; session_id={}; bytes={}; frame_bytes={}; stopped={}",
                              self->id_, bytes, frame->size(), self->stopped_);

                // 第 3 步：停止后的成功/取消结果都不再续发，也不重复注销。
                if (self->stopped_) {
                    return;
                }
                if (error) {
                    spdlog::error("Write failed; session_id={}; reason={}",
                                  self->id_, error.message());
                    self->stop();
                    return;
                }

                // 第 4 步：正常写完后启动下一帧；当前 frame 随本回调释放。
                self->write_next();
            }));
}

} // namespace uuchat::chat
