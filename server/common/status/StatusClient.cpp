#include "StatusClient.h"

#include "status.grpc.pb.h"
#include <grpcpp/grpcpp.h>

#include <chrono>
#include <stdexcept>

namespace uuchat::rpc {

struct StatusClient::Impl {
    std::unique_ptr<uuchat::status::StatusService::Stub> stub;
    // stub 持有通道；业务身份由各调用方持有，每次创建独立请求和 context。
    explicit Impl(const std::string& address)
        : stub(uuchat::status::StatusService::NewStub(
              grpc::CreateChannel(address, grpc::InsecureChannelCredentials()))) {}
};

// 主程序只传递标准库类型，不包含 gRPC 或 protobuf 头文件。
StatusClient::StatusClient(std::string address)
    : impl_(std::make_unique<Impl>(address)) {}

// Impl 必须在完整定义所在的 DLL 中销毁。
StatusClient::~StatusClient() = default;

// 首次连接允许等待通道就绪，但仍受截止时间约束；失败不在客户端内重试。
void StatusClient::renew(const ChatNode& node) {
    uuchat::status::NodeRequest request;
    request.set_instance_id(node.instance_id);
    request.set_host(node.host);
    request.set_port(node.port);
    grpc::ClientContext context;
    context.set_wait_for_ready(true);
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(1));
    uuchat::status::NodeReply reply;
    const auto result = impl_->stub->RenewNode(&context, request, &reply);
    if (!result.ok()) throw std::runtime_error("RenewNode failed: " + result.error_message());
}

// 与续租串行执行；状态服务不可达时交由租约自然过期。
void StatusClient::remove(const std::string& instance_id) {
    uuchat::status::NodeRequest request;
    request.set_instance_id(instance_id);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(1));
    uuchat::status::NodeReply reply;
    const auto result = impl_->stub->RemoveNode(&context, request, &reply);
    if (!result.ok()) throw std::runtime_error("RemoveNode failed: " + result.error_message());
}

// RPC 成功与目录为空分别表达；目录选好节点后返回普通值对象。
std::optional<ChatNode> StatusClient::get_available() {
    grpc::ClientContext context;
    context.set_wait_for_ready(true);
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(1));
    uuchat::status::NodeRequest request;
    uuchat::status::NodeReply reply;
    const auto result = impl_->stub->GetAvailableNode(&context, request, &reply);
    if (!result.ok()) throw std::runtime_error("GetAvailableNode failed: " + result.error_message());
    if (!reply.available()) return std::nullopt;
    return ChatNode{reply.instance_id(), reply.host(), static_cast<std::uint16_t>(reply.port())};
}

} // namespace uuchat::rpc
