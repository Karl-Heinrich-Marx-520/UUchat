#include "varify.grpc.pb.h"

#include <grpcpp/grpcpp.h>
#include <sw/redis++/redis++.h>

#include <chrono>
#include <iostream>
#include <random>
#include <string>

namespace {

// 使用线程局部随机数引擎生成 100000 到 999999 之间的验证码。
std::string make_verification_code() {
    static thread_local std::mt19937 generator(std::random_device{}());
    std::uniform_int_distribution<int> distribution(100000, 999999);
    return std::to_string(distribution(generator));
}

using Request = uuchat::varify::GetCodeRequest;
using Reply = uuchat::varify::GetCodeReply;
using Service = uuchat::varify::VarifyService::Service;

// 验证码在 Redis 中的 TTL；单元 08 之前由 GateServer 持有这个值。
constexpr int kVerificationExpireSeconds = 300;

// 为验证码键增加业务前缀，避免和其他 Redis 数据混用。
std::string verification_key(const std::string& email) {
    return "uuchat:verify:" + email;
}

class VarifyServiceImpl final : public Service {
public:
    // 服务端现在持有 Redis 连接，验证码的读写都发生在本进程。
    VarifyServiceImpl() : redis_("tcp://127.0.0.1:6379") {}

    // 处理验证码申请，在 Redis 写入成功后才向调用方返回验证码。
    grpc::Status GetCode(grpc::ServerContext*,
                         const Request* request,
                         Reply* reply) override {
        // 第 1 步：读取 protobuf 请求中的邮箱字段。
        if (request->email().empty()) {
            // 第 2 步：业务输入错误作为正常 RPC 响应返回。
            reply->set_accepted(false);
            reply->set_error_code(1002);
            reply->set_message("email is empty");
            return grpc::Status::OK;
        }

        // 第 3 步：生成验证码写入 Redis，失败时向客户端报告存储不可用。
        reply->set_accepted(true);
        reply->set_error_code(0);
        const auto code = make_verification_code();
        try {
            redis_.set(verification_key(request->email()), code,
                       std::chrono::seconds(kVerificationExpireSeconds));
        } catch (const sw::redis::Error& error) {
            std::cerr << "Redis SET failed: " << error.what() << '\n';
            reply->set_accepted(false);
            reply->set_error_code(1004);
            reply->set_message("storage unavailable");
            return grpc::Status::OK;
        }
        reply->set_message("verification request accepted");
        reply->set_code(code);
        return grpc::Status::OK;
    }

    // 校验验证码；成功后删除 Redis 记录，形成一次性消费。
    grpc::Status VerifyCode(grpc::ServerContext*,
                            const uuchat::varify::VerifyCodeRequest* request,
                            uuchat::varify::VerifyCodeReply* reply) override {
        if (request->email().empty() || request->code().empty()) {
            reply->set_accepted(false);
            reply->set_error_code(1002);
            reply->set_message("email or code is empty");
            return grpc::Status::OK;
        }

        std::string stored;
        try {
            const auto value = redis_.get(verification_key(request->email()));
            if (!value) {
                reply->set_accepted(false);
                reply->set_error_code(1006);
                reply->set_message("verification code expired");
                return grpc::Status::OK;
            }
            stored = *value;
        } catch (const sw::redis::Error& error) {
            std::cerr << "Redis GET failed: " << error.what() << '\n';
            reply->set_accepted(false);
            reply->set_error_code(1004);
            reply->set_message("storage unavailable");
            return grpc::Status::OK;
        }

        if (stored != request->code()) {
            reply->set_accepted(false);
            reply->set_error_code(1005);
            reply->set_message("verification code is incorrect");
            return grpc::Status::OK;
        }

        try {
            redis_.del(verification_key(request->email()));
        } catch (const sw::redis::Error& error) {
            std::cerr << "Redis DEL failed: " << error.what() << '\n';
            reply->set_accepted(false);
            reply->set_error_code(1004);
            reply->set_message("storage unavailable");
            return grpc::Status::OK;
        }

        reply->set_accepted(true);
        reply->set_error_code(0);
        reply->set_message("verification code verified");
        return grpc::Status::OK;
    }

private:
    sw::redis::Redis redis_;
};

} // namespace

// 创建并运行独立的 gRPC 服务，直到进程收到退出信号。
int main(int argc, char* argv[]) {
    // 第 1 步：使用命令行地址或默认地址创建监听端点。
    const std::string address = argc >= 2 ? argv[1] : "127.0.0.1:50051";
    VarifyServiceImpl service;      // ① 你的业务对象(继承生成的 Service 基类)
    grpc::ServerBuilder builder;    // ② 配置器(只负责"描述"要怎么建 server)
    builder.AddListeningPort(address, grpc::InsecureServerCredentials());    //    → 告诉 builder:监听哪个地址、用什么凭证
    builder.RegisterService(&service);    //    → 告诉 builder:哪个对象处理哪些方法

    // 第 2 步：构建服务并开始监听；服务对象由 main 持有到 Wait 返回。
    auto server = builder.BuildAndStart();    // ③ 运行时(真正干活的对象)
    if (!server) {
        std::cerr << "failed to start gRPC server\n";
        return 1;
    }

    // 第 3 步：阻塞等待服务退出，保持 service 和 server 的生命周期。
    std::cout << "VarifyGrpcServer listening on " << address << '\n';
    server->Wait();    //    → 阻塞,直到被 Shutdown
    return 0;
}
