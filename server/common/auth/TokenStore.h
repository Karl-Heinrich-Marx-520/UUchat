#pragma once

#include <sw/redis++/redis++.h>

#include <cstdint>
#include <string>

namespace uuchat::auth {

inline constexpr int kTokenExpireSeconds = 3600;

// 两个进程各自拥有 Redis 客户端，共享凭据记录；当前只支持一个 GateServer。
class TokenStore final {
public:
    // 使用本机已有 Redis，设置连接和命令超时；不在构造时执行网络命令。
    TokenStore();

    // 仅由 GateServer 启动时调用；新账号批次使上次进程签发的 Token 失效。
    void begin_account_epoch();

    // 仅在 begin_account_epoch 后、密码校验成功时调用；写入成功才返回 Token。
    std::string issue(std::int64_t user_id);

    // ChatServer 逻辑线程调用；同时检查批次、用户 ID 和 Redis TTL，不消费 Token。
    bool verify(std::int64_t user_id, const std::string& token);

private:
    sw::redis::Redis redis_;
    std::string account_epoch_;
};

} // namespace uuchat::auth
