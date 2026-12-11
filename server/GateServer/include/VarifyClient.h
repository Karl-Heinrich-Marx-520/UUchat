#pragma once

#include <string>
#include <memory>
#include <string_view>

namespace uuchat::gate {

// 表示一次 gRPC 调用是否成功。
enum class VarifyClientError {
    none,
    failed,
};

struct VarifyGetCodeResult {
    VarifyClientError error = VarifyClientError::none;
    bool accepted = false;
    int error_code = 0;
    std::string message;
    std::string code;
};

struct VarifyVerifyCodeResult {
    VarifyClientError error = VarifyClientError::none;
    bool accepted = false;
    int error_code = 0;
    std::string message;
};

// 通过 gRPC 调用 VarifyGrpcServer 请求验证码；内部按需创建共享通道。
class VarifyClient final {
public:
    // 保存 gRPC 服务器地址；连接在第一次 RPC 时建立。
    explicit VarifyClient(std::string server_address);

    ~VarifyClient();

    VarifyClient(const VarifyClient&) = delete;
    VarifyClient& operator=(const VarifyClient&) = delete;

    // 发起一次 GetCode RPC，把响应转成供 LogicSystem 使用的结构。
    VarifyGetCodeResult get_code(std::string_view email);

    // 发起一次 VerifyCode RPC，把响应转成供 LogicSystem 使用的结构。
    VarifyVerifyCodeResult verify_code(std::string_view email,
                                       std::string_view code);

private:
    // 前置声明 gRPC 生成的 stub 类型，避免在头文件里拖入全部 gRPC 头。
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace uuchat::gate
