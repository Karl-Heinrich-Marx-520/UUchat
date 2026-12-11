#pragma once

#include "MessageDispatcher.h"

#include <deque>
#include <mutex>
#include <sw/redis++/redis++.h>

#include <atomic>
#include <functional>
#include <future>
#include <string>
#include <thread>

namespace uuchat::chat {

// 按实例频道转发业务通知帧；订阅线程只提交本地投递。
class MessageRelay final {
public:
    // 生成本实例 ID 并先订阅对应频道，再允许 ChatServer 启动。
    explicit MessageRelay(std::function<void(business::PendingDelivery)> on_message);
    // 停止并等待订阅线程，调用方必须让回调目标活到线程结束。
    ~MessageRelay();
    MessageRelay(const MessageRelay&) = delete;
    MessageRelay& operator=(const MessageRelay&) = delete;

    // 向目标实例频道发布；失败只记录日志，不改变已完成的业务结果。
    void publish_to(const std::string& instance_id,
                    const business::PendingDelivery& delivery);
    // 停止订阅线程并等待退出，可重复调用。
    void stop();

    // 构造后不变，供在线登记复用本次进程的身份；不暴露发布连接。
    const std::string& instance_id() const noexcept;

private:
    // 独占订阅连接，断线后重建；收到本实例频道消息时不直接访问 Session。
    void consume(std::promise<void> ready);
    // 由订阅线程独占 publisher_；取出所有排队目标并发布。
    void publish_pending();

    struct OutboundMessage {
        std::string channel;
        std::string payload;
    };

    std::string instance_id_;
    std::function<void(business::PendingDelivery)> on_message_;
    sw::redis::Redis publisher_;
    // 多个业务线程可提交目标消息；网络发布由 consume 所在线程执行。
    std::mutex outbound_mutex_;
    std::deque<OutboundMessage> outbound_;
    std::atomic_bool stopped_{false};
    std::thread thread_;
};

} // namespace uuchat::chat
