#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace uuchat::rpc {

// 跨 DLL 传递的节点值；不暴露 protobuf 类型。
struct ChatNode {
    std::string instance_id;
    std::string host;
    std::uint16_t port;
};

// gRPC 类型只存在于 DLL 内，避免主程序 MySQL/OpenSSL 与 BoringSSL 混用。
class StatusClient final {
public:
    // 只保存通道；不执行网络请求，调用方须串行调用成员函数。
    explicit StatusClient(std::string address);
    // 在 DLL 内释放通道和生成的协议对象。
    ~StatusClient();
    StatusClient(const StatusClient&) = delete;
    StatusClient& operator=(const StatusClient&) = delete;

    // 登记或续期；RPC 最多等待 1 秒，失败抛出 runtime_error。
    void renew(const ChatNode& node);
    // 精确注销本实例；RPC 最多等待 1 秒，失败由调用方交给租约收尾。
    void remove(const std::string& instance_id);

    // 空值表示没有有效节点；RPC 失败抛出 runtime_error，最多等待 1 秒。
    std::optional<ChatNode> get_available();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace uuchat::rpc
