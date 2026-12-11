#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace uuchat::rpc {

// 跨 DLL 传递的连接位置；不暴露 protobuf 或 ChatServer Session 对象。
struct SessionLocation {
    std::string instance_id;
    std::string session_id;
};

// Session 目录的同步 RPC 客户端；调用方负责串行调用及安排执行线程。
class SessionClient final {
public:
    // 只创建通道，不访问目录；gRPC/BoringSSL 类型留在 DLL 内。
    explicit SessionClient(std::string address);
    // Impl 在 DLL 内完整定义并销毁。
    ~SessionClient();
    SessionClient(const SessionClient&) = delete;
    SessionClient& operator=(const SessionClient&) = delete;

    // 登记或续租一个位置；最多等待 1 秒，RPC 失败抛出 runtime_error。
    void renew(std::int64_t user_id, const SessionLocation& location);
    // 精确注销一个位置；重复注销成功，RPC 失败抛出 runtime_error。
    void remove(std::int64_t user_id, const SessionLocation& location);
    // 空 vector 表示离线；RPC 失败抛异常，不能将其解释为离线。
    std::vector<SessionLocation> find(std::int64_t user_id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace uuchat::rpc
