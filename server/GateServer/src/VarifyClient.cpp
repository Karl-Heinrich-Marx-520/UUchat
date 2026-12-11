#include "VarifyClient.h"

#include "varify.grpc.pb.h"

#include <grpcpp/grpcpp.h>

#include <memory>
#include <utility>

namespace uuchat::gate {

// 用 Pimpl 持有 gRPC 通道和 stub，隔离 gRPC 生成的头文件。
struct VarifyClient::Impl {
    std::shared_ptr<grpc::Channel> channel;
    std::unique_ptr<uuchat::varify::VarifyService::StubInterface> stub;

    explicit Impl(std::string server_address)
        : channel(grpc::CreateChannel(server_address,
                                      grpc::InsecureChannelCredentials())),
          stub(uuchat::varify::VarifyService::NewStub(channel)) {}
};

VarifyClient::VarifyClient(std::string server_address)
    : impl_(std::make_unique<Impl>(std::move(server_address))) {}

VarifyClient::~VarifyClient() = default;

// 发起一次同步 RPC；grpc::Status 的 OK 表示传输层成功，业务结果看 accepted。
VarifyGetCodeResult VarifyClient::get_code(std::string_view email) {
    VarifyGetCodeResult result;
    uuchat::varify::GetCodeRequest request;
    request.set_email(std::string(email));

    uuchat::varify::GetCodeReply reply;
    grpc::ClientContext context;
    const auto status = impl_->stub->GetCode(&context, request, &reply);
    if (!status.ok()) {
        result.error = VarifyClientError::failed;
        result.message = status.error_message();
        return result;
    }

    result.accepted = reply.accepted();
    result.error_code = reply.error_code();
    result.message = reply.message();
    result.code = reply.code();
    return result;
}

// 发起一次同步 RPC；错误分层与 get_code 相同，只是没有验证码字段。
VarifyVerifyCodeResult VarifyClient::verify_code(std::string_view email,
                                                 std::string_view code) {
    VarifyVerifyCodeResult result;
    uuchat::varify::VerifyCodeRequest request;
    request.set_email(std::string(email));
    request.set_code(std::string(code));

    uuchat::varify::VerifyCodeReply reply;
    grpc::ClientContext context;
    const auto status = impl_->stub->VerifyCode(&context, request, &reply);
    if (!status.ok()) {
        result.error = VarifyClientError::failed;
        result.message = status.error_message();
        return result;
    }

    result.accepted = reply.accepted();
    result.error_code = reply.error_code();
    result.message = reply.message();
    return result;
}

} // namespace uuchat::gate
