#include "SessionDirectory.h"

#include <chrono>
#include <vector>

namespace uuchat::status {
namespace {
// 与 ChatServer 现有在线位置共用键格式，接入期间不需要迁移 Redis 数据。
std::string user_key(std::int64_t user_id) {
    return "uuchat:presence:user:" + std::to_string(user_id);
}

// StatusServer 使用现有本机 Redis，并为同步命令设置有限等待时间。
sw::redis::ConnectionOptions redis_options() {
    sw::redis::ConnectionOptions options;
    options.host = "127.0.0.1";
    options.port = 6379;
    options.connect_timeout = std::chrono::milliseconds(500);
    options.socket_timeout = std::chrono::milliseconds(500);
    return options;
}

// Redis 成员使用现有的 instance UUID 和 Session UUID 组合格式。
std::string member(const SessionPosition& location) {
    return location.instance_id + ":" + location.session_id;
}
} // namespace

// 构造时确认 Redis 可用，避免服务启动后才发现在线目录不可读写。
SessionDirectory::SessionDirectory() : redis_(redis_options()) {
    redis_.ping();
}

// 原子清除用户的过期成员、刷新目标位置并延长集合键 TTL。
void SessionDirectory::renew(std::int64_t user_id, const SessionPosition& location) {
    constexpr char script[] = R"(
        local now = tonumber(ARGV[3])
        redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', now)
        redis.call('ZADD', KEYS[1], now + tonumber(ARGV[2]), ARGV[1])
        redis.call('PEXPIRE', KEYS[1], ARGV[2])
        return 1
    )";
    redis_.eval<long long>(script, {user_key(user_id)},
        {member(location),
         std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(kLease).count()),
         redis_time_ms()});
}

// ZREM 只匹配实例和 Session 的完整成员，不清除账号的其他在线连接。
void SessionDirectory::remove(std::int64_t user_id, const SessionPosition& location) {
    redis_.zrem(user_key(user_id), member(location));
}

// 原子清理过期成员并读取剩余位置，避免把过期连接报告为在线。
std::vector<SessionPosition> SessionDirectory::find(std::int64_t user_id) {
    constexpr char script[] = R"(
        redis.call('ZREMRANGEBYSCORE', KEYS[1], '-inf', ARGV[1])
        return redis.call('ZRANGE', KEYS[1], 0, -1)
    )";
    const auto members = redis_.eval<std::vector<std::string>>(
        script, {user_key(user_id)}, {redis_time_ms()});
    std::vector<SessionPosition> locations;
    locations.reserve(members.size());
    for (const auto& value : members) {
        const auto separator = value.find(':');
        locations.push_back({value.substr(0, separator), value.substr(separator + 1)});
    }
    return locations;
}

// Redis TIME 返回秒和微秒；转换成毫秒后交给租约 Lua 脚本。
std::string SessionDirectory::redis_time_ms() {
    const auto clock = redis_.command<std::vector<std::string>>("TIME");
    return std::to_string(std::stoll(clock.at(0)) * 1000 + std::stoll(clock.at(1)) / 1000);
}

} // namespace uuchat::status
