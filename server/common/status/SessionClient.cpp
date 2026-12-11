#include "SessionClient.h"

#include "status.grpc.pb.h"
#include <grpcpp/grpcpp.h>

#include <chrono>
#include <stdexcept>

namespace uuchat::rpc {

struct SessionClient::Impl {
    std::unique_ptr<uuchat::status::StatusService::Stub> stub;

    // stub 持有通道；每次 RPC 独立创建请求和 context。
    explicit Impl(const std::string& address)
        : stub(uuchat::status::StatusService::NewStub(
              grpc::CreateChannel(address, grpc::InsecureChannelCredentials()))) {}
};

// 公共头只包含普通 C++ 类型，主程序不直接链接 gRPC 静态库。
SessionClient::SessionClient(std::string address)
    : impl_(std::make_unique<Impl>(address)) {}

// 在完整类型可见的 DLL 编译单元释放 stub 和通道。
SessionClient::~SessionClient() = default;

// 等待通道就绪也计入 1 秒期限；不在 RPC 客户端自动重试业务。
void SessionClient::renew(std::int64_t user_id, const SessionLocation& location) {
    uuchat::status::SessionRequest request;
    request.set_user_id(user_id);
    request.set_instance_id(location.instance_id);
    request.set_session_id(location.session_id);
    grpc::ClientContext context;
    context.set_wait_for_ready(true);
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(1));
    uuchat::status::SessionReply reply;
    const auto result = impl_->stub->RenewSession(&context, request, &reply);
    if (!result.ok()) throw std::runtime_error("RenewSession failed: " + result.error_message());
}

// 注销成功只需要 RPC 状态；调用方先停止本地续租，再提交本次操作。
void SessionClient::remove(std::int64_t user_id, const SessionLocation& location) {
    uuchat::status::SessionRequest request;
    request.set_user_id(user_id);
    request.set_instance_id(location.instance_id);
    request.set_session_id(location.session_id);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(1));
    uuchat::status::SessionReply reply;
    const auto result = impl_->stub->RemoveSession(&context, request, &reply);
    if (!result.ok()) throw std::runtime_error("RemoveSession failed: " + result.error_message());
}

// 成功后复制位置集合；异常保留目录故障与空集合之间的区别。
std::vector<SessionLocation> SessionClient::find(std::int64_t user_id) {
    uuchat::status::SessionRequest request;
    request.set_user_id(user_id);
    grpc::ClientContext context;
    context.set_wait_for_ready(true);
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(1));
    uuchat::status::SessionLocationsReply reply;
    const auto result = impl_->stub->GetUserSessions(&context, request, &reply);
    if (!result.ok()) throw std::runtime_error("GetUserSessions failed: " + result.error_message());
    std::vector<SessionLocation> locations;
    locations.reserve(reply.sessions_size());
    for (const auto& item : reply.sessions()) {
        locations.push_back({item.instance_id(), item.session_id()});
    }
    return locations;
}

} // namespace uuchat::rpc
