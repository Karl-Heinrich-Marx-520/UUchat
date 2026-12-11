#pragma once

#include <sw/redis++/redis++.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace uuchat::status {

struct ChatNode {
    std::string instance_id;
    std::string host;
    std::uint16_t port = 0;
};

// Redis 是节点状态的唯一来源；租约过期后节点不再参与分配。
class NodeDirectory final {
public:
    static constexpr auto kLease = std::chrono::seconds(15);

    // 启动时确认 Redis 可用；RPC 可并发调用，连接由 Redis++ 连接池管理。
    NodeDirectory();

    // 刷新节点地址和租约；同一 instance_id 表示同一个运行中实例。
    void renew(const ChatNode& node);
    // 精确删除节点登记，其他实例的租约不受影响。
    void remove(const std::string& instance_id);
    // 清理过期节点并轮询返回一个仍在租期内的节点。
    std::optional<ChatNode> get_available();

private:
    // 使用 Redis 服务端时钟，避免不同服务器的本机时钟偏差影响租约。
    std::string redis_time_ms();

    sw::redis::Redis redis_;
};

} // namespace uuchat::status
