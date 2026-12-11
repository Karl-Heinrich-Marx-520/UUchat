#include "NodeDirectory.h"

#include <nlohmann/json.hpp>
#include <chrono>
#include <vector>

namespace uuchat::status {
namespace {
constexpr char kLeaseKey[] = "uuchat:status:nodes:lease";
constexpr char kAddressKey[] = "uuchat:status:nodes:address";
constexpr char kRoundRobinKey[] = "uuchat:status:nodes:round_robin";

// StatusServer 使用本机 Redis，并为同步命令设置有限等待时间。
sw::redis::ConnectionOptions redis_options() {
    sw::redis::ConnectionOptions options;
    options.host = "127.0.0.1";
    options.port = 6379;
    options.connect_timeout = std::chrono::milliseconds(500);
    options.socket_timeout = std::chrono::milliseconds(500);
    return options;
}
} // namespace

// 构造时确认 Redis 可用，避免服务启动后才发现节点目录不可写。
NodeDirectory::NodeDirectory() : redis_(redis_options()) {
    redis_.ping();
}

// 原子清理过期成员并刷新本实例截止时间和可连接地址。
void NodeDirectory::renew(const ChatNode& node) {
    constexpr char script[] = R"(
        local now = tonumber(ARGV[3])
        local expired = redis.call('ZRANGEBYSCORE', KEYS[1], '-inf', now)
        for _, instance_id in ipairs(expired) do
            redis.call('HDEL', KEYS[2], instance_id)
        end
        redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', now)
        redis.call('ZADD', KEYS[1], now + tonumber(ARGV[4]), ARGV[1])
        redis.call('HSET', KEYS[2], ARGV[1], ARGV[2])
        return 1
    )";
    const auto address = nlohmann::json{{"host", node.host}, {"port", node.port}}.dump();
    redis_.eval<long long>(script, {kLeaseKey, kAddressKey},
        {node.instance_id, address, redis_time_ms(),
         std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(kLease).count())});
}

// 从租约集合和地址表中同时删除指定实例。
void NodeDirectory::remove(const std::string& instance_id) {
    constexpr char script[] = R"(
        redis.call('ZREM', KEYS[1], ARGV[1])
        redis.call('HDEL', KEYS[2], ARGV[1])
        return 1
    )";
    redis_.eval<long long>(script, {kLeaseKey, kAddressKey}, {instance_id});
}

// 清理过期地址后用 Redis 计数器在当前有效节点中轮询选择。
std::optional<ChatNode> NodeDirectory::get_available() {
    constexpr char script[] = R"(
        local now = tonumber(ARGV[1])
        local expired = redis.call('ZRANGEBYSCORE', KEYS[1], '-inf', now)
        for _, instance_id in ipairs(expired) do
            redis.call('HDEL', KEYS[2], instance_id)
        end
        redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', now)
        local nodes = redis.call('ZRANGE', KEYS[1], 0, -1)
        if #nodes == 0 then return {} end
        table.sort(nodes)
        local index = (redis.call('INCR', KEYS[3]) - 1) % #nodes + 1
        local instance_id = nodes[index]
        return {instance_id, redis.call('HGET', KEYS[2], instance_id)}
    )";
    const auto result = redis_.eval<std::vector<std::string>>(
        script, {kLeaseKey, kAddressKey, kRoundRobinKey}, {redis_time_ms()});
    if (result.empty()) return std::nullopt;

    const auto address = nlohmann::json::parse(result.at(1));
    return ChatNode{result.at(0), address.at("host").get<std::string>(),
                    address.at("port").get<std::uint16_t>()};
}

// Redis 3.0 的 Lua 环境不允许在写操作脚本中调用 TIME，因此由命令读取后传入。
std::string NodeDirectory::redis_time_ms() {
    const auto clock = redis_.command<std::vector<std::string>>("TIME");
    return std::to_string(std::stoll(clock.at(0)) * 1000 + std::stoll(clock.at(1)) / 1000);
}

} // namespace uuchat::status
