#include "TokenStore.h"

#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <cassert>
#include <chrono>
#include <stdexcept>

namespace uuchat::auth {
namespace {

constexpr char kAccountEpochKey[] = "uuchat:auth:account_epoch";

// 为现有单机 Redis 设置有限等待，避免逻辑线程无限等待存储响应。
sw::redis::ConnectionOptions connection_options() {
    sw::redis::ConnectionOptions options;
    options.host = "127.0.0.1";
    options.port = 6379;
    options.connect_timeout = std::chrono::milliseconds(500);
    options.socket_timeout = std::chrono::milliseconds(500);
    return options;
}

// 系统随机源生成 32 字节并编码为 64 个十六进制字符；不由用户 ID 推导。
std::string random_token() {
    std::array<unsigned char, 32> bytes{};
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        throw std::runtime_error("token random generation failed");
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string token;
    token.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        token.push_back(hex[byte >> 4]);
        token.push_back(hex[byte & 15]);
    }
    return token;
}

// Token 本身是随机值；业务前缀隔离已有验证码键，不扫描或清空 Redis。
std::string token_key(const std::string& token) {
    return "uuchat:auth:token:" + token;
}

} // namespace

// GateServer 与 ChatServer 不共享 C++ 对象，只共享 Redis 中的数据。
TokenStore::TokenStore() : redis_(connection_options()) {}

// LogicSystem 构造时执行，处理首个 HTTP 请求前切换批次，拒绝旧凭据。
void TokenStore::begin_account_epoch() {
    account_epoch_ = random_token();
    redis_.set(kAccountEpochKey, account_epoch_);
}

// 记录保存签发批次和用户 ID；过期键由 Redis 清理，多个登录 Token 可同时有效。
std::string TokenStore::issue(std::int64_t user_id) {
    assert(!account_epoch_.empty());
    auto token = random_token();
    redis_.set(token_key(token), account_epoch_ + ":" + std::to_string(user_id),
               std::chrono::seconds(kTokenExpireSeconds));
    return token;
}

// Lua 把两个 GET 合为一次不可穿插的判断，避免重启更新批次夹在两次读取中间。
bool TokenStore::verify(std::int64_t user_id, const std::string& token) {
    constexpr char script[] = R"(
        local epoch = redis.call('GET', KEYS[1])
        local credential = redis.call('GET', KEYS[2])
        if epoch and credential == epoch .. ':' .. ARGV[1] then
            return 1
        end
        return 0
    )";
    return redis_.eval<long long>(script, {kAccountEpochKey, token_key(token)},
                                  {std::to_string(user_id)}) == 1;
}

} // namespace uuchat::auth
