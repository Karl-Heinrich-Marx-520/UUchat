#pragma once

#include <cstddef>
#include <string_view>

namespace uuchat::gate {

// GateServer 当前阶段使用的业务错误码。
enum class ErrorCode : int {
    success = 0,
    invalid_json = 1001,
    invalid_email = 1002,
    route_not_found = 1003,
    storage_unavailable = 1004,
    verification_code_invalid = 1005,
    verification_code_expired = 1006,
    invalid_registration = 1007,
    username_exists = 1008,
    invalid_login = 1009,
    invalid_credentials = 1010,
    chat_service_unavailable = 1011,
};

// 把强类型错误码转换成 JSON 中使用的整数。
constexpr int to_int(ErrorCode code) noexcept {
    return static_cast<int>(code);
}

// 当前阶段允许的 HTTP 请求体大小。
inline constexpr std::size_t kMaxRequestBodyBytes = 16 * 1024;

// 开发模式验证码的有效时间，实际过期由 VarifyGrpcServer 的 Redis TTL 控制。
inline constexpr int kVerificationExpireSeconds = 300;

// 当前开发环境使用的验证码 gRPC 服务地址；正式环境应由配置或部署注入。
inline constexpr std::string_view kVarifyServerAddress = "127.0.0.1:50051";

} // namespace uuchat::gate
