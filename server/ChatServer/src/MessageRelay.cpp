#include <winsock2.h>

#include "MessageRelay.h"

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <hiredis/hiredis.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace uuchat::chat {
namespace {
constexpr char kChannelPrefix[] = "uuchat:chat:instance:";

// 一个 ChatServer 实例只订阅以自身 UUID 结尾的频道。
std::string instance_channel(const std::string& instance_id) {
    return std::string(kChannelPrefix) + instance_id;
}

// 发布连接沿用项目现有 Redis 地址和有限等待时间。
sw::redis::ConnectionOptions redis_options() {
    sw::redis::ConnectionOptions options;
    options.host = "127.0.0.1";
    options.port = 6379;
    options.connect_timeout = std::chrono::milliseconds(500);
    options.socket_timeout = std::chrono::milliseconds(500);
    return options;
}

using Context = std::unique_ptr<redisContext, decltype(&redisFree)>;
using Reply = std::unique_ptr<redisReply, decltype(&freeReplyObject)>;

// 建立独立订阅连接，并读取 Redis 的订阅确认。
Context subscribe(const std::string& channel) {
    const timeval timeout{0, 500000};
    Context context(redisConnectWithTimeout("127.0.0.1", 6379, timeout), redisFree);
    if (!context || context->err) throw std::runtime_error("Redis subscriber connection failed");
    redisSetTimeout(context.get(), timeout);
    Reply response(static_cast<redisReply*>(redisCommand(context.get(), "SUBSCRIBE %s", channel.c_str())),
                   freeReplyObject);
    if (!response || response->type != REDIS_REPLY_ARRAY || response->elements != 3
        || response->element[0]->type != REDIS_REPLY_STRING
        || std::string_view(response->element[0]->str, response->element[0]->len) != "subscribe") {
        throw std::runtime_error("Redis subscription failed");
    }
    return context;
}
} // namespace

// 订阅确认先于构造完成，避免实例登记后消息发到尚未订阅的频道。
MessageRelay::MessageRelay(std::function<void(business::PendingDelivery)> on_message)
    : instance_id_(boost::uuids::to_string(boost::uuids::random_generator()())),
      on_message_(std::move(on_message)), publisher_(redis_options()) {
    std::promise<void> ready;
    auto result = ready.get_future();
    thread_ = std::thread(&MessageRelay::consume, this, std::move(ready));
    try {
        result.get();
    } catch (...) {
        thread_.join();
        throw;
    }
}

MessageRelay::~MessageRelay() { stop(); }

// 返回稳定的实例 ID；Server 把副本交给在线登记器，双方没有生命周期借用。
const std::string& MessageRelay::instance_id() const noexcept { return instance_id_; }

// 将目标实例频道与完整投递一起排队，不阻塞目录查询 worker 或业务线程。
void MessageRelay::publish_to(const std::string& instance_id,
                              const business::PendingDelivery& delivery) {
    const auto payload = nlohmann::json{
        {"delivery", {
            {"recipient_id", delivery.recipient_id},
            {"notification", {
                {"id", delivery.notification.id},
                {"body", delivery.notification.body}
            }}
        }}
    }.dump();
    std::lock_guard lock(outbound_mutex_);
    outbound_.push_back({instance_channel(instance_id), payload});
}

// 订阅线程独占 Redis 发布客户端；失败仅丢弃本次 Pub/Sub 通知。
void MessageRelay::publish_pending() {
    std::deque<OutboundMessage> pending;
    {
        std::lock_guard lock(outbound_mutex_);
        pending.swap(outbound_);
    }
    for (const auto& message : pending) {
        try {
            publisher_.publish(message.channel, message.payload);
        } catch (const sw::redis::Error& error) {
            spdlog::warn("Message relay publish failed; channel={}; reason={}",
                         message.channel, error.what());
        }
    }
}

// 等待 select 的短超时后退出，确保销毁目标前不再提交回调。
void MessageRelay::stop() {
    stopped_ = true;
    if (thread_.joinable()) thread_.join();
}

// 单线程独占订阅 socket；收到本实例频道消息后只提交本地投递。
void MessageRelay::consume(std::promise<void> ready) {
    bool initial = true;
    while (!stopped_) {
        try {
            auto context = subscribe(instance_channel(instance_id_));
            if (initial) {
                ready.set_value();
                initial = false;
            }
            while (!stopped_) {
                publish_pending();
                fd_set sockets;
                FD_ZERO(&sockets);
                FD_SET(context->fd, &sockets);
                timeval wait{0, 200000};
                const auto result = select(0, &sockets, nullptr, nullptr, &wait);
                if (result < 0) throw std::runtime_error("Redis subscriber select failed");
                if (result == 0) continue;
                if (redisBufferRead(context.get()) != REDIS_OK)
                    throw std::runtime_error("Redis subscriber disconnected");
                void* raw = nullptr;
                while (redisGetReplyFromReader(context.get(), &raw) == REDIS_OK && raw) {
                    Reply reply(static_cast<redisReply*>(raw), freeReplyObject);
                    raw = nullptr;
                    if (reply->type != REDIS_REPLY_ARRAY || reply->elements != 3
                        || reply->element[2]->type != REDIS_REPLY_STRING) continue;
                    business::PendingDelivery delivery{};
                    try {
                        const auto input = nlohmann::json::parse(
                            std::string_view(reply->element[2]->str, reply->element[2]->len));
                        const auto& item = input.at("delivery");
                        const auto& notification = item.at("notification");
                        delivery = {item.at("recipient_id").get<std::int64_t>(),
                            {notification.at("id").get<protocol::MessageId>(),
                             notification.at("body").get<std::string>()}};
                    } catch (const nlohmann::json::exception&) {
                        // 单条通知格式错误只丢弃本条，不进入外层 Redis 断线重连。
                        continue;
                    }
                    on_message_(std::move(delivery));
                }
            }
        } catch (const std::exception& error) {
            if (initial) {
                ready.set_exception(std::current_exception());
                return;
            }
            if (!stopped_) {
                spdlog::warn("Message relay subscriber disconnected: {}", error.what());
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        }
    }
}

} // namespace uuchat::chat
