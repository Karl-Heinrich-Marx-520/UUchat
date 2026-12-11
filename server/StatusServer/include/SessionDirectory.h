#pragma once

#include <sw/redis++/redis++.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace uuchat::status {

struct SessionPosition {
    std::string instance_id;
    std::string session_id;
};

// Redis 是跨实例 Session 位置的唯一来源；每个位置独立按租约过期。
class SessionDirectory final {
public:
    static constexpr auto kLease = std::chrono::seconds(15);

    // 使用 StatusServer 独立 Redis 客户端；构造时确认目录可访问。
    SessionDirectory();

    // 创建或刷新一条租约；RPC 边界保证正用户 ID 及非空、不含 ':' 的位置 ID。
    void renew(std::int64_t user_id, const SessionPosition& location);
    // 精确删除一个实例上的一个 Session，不影响同账号的其他连接。
    void remove(std::int64_t user_id, const SessionPosition& location);
    // 清理过期位置并返回当前用户仍有效的全部 Session。
    std::vector<SessionPosition> find(std::int64_t user_id);

private:
    // Redis 3.0 的 Lua 写脚本不能读取 TIME，因此先取得 Redis 服务端毫秒时间。
    std::string redis_time_ms();

    sw::redis::Redis redis_;
};

} // namespace uuchat::status
