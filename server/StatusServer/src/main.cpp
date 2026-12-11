#include "NodeDirectory.h"
#include "StatusService.h"

#include <grpcpp/grpcpp.h>
#include <spdlog/spdlog.h>
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>

// 启动 gRPC 节点与 Session 目录；Redis 与 RPC 服务都先构造成功再接收请求。
int main(int argc, char* argv[]) {
    try {
        const std::string address = argc > 1 ? argv[1] : "127.0.0.1:50052";
        uuchat::status::NodeDirectory directory;
        uuchat::status::SessionDirectory session_directory;
        uuchat::status::StatusServiceImpl service(directory, session_directory);

        grpc::ServerBuilder builder;
        builder.AddListeningPort(address, grpc::InsecureServerCredentials());
        builder.RegisterService(&service);
        auto server = builder.BuildAndStart();
        if (!server) throw std::runtime_error("failed to start StatusServer on " + address);

        // gRPC 自己处理 RPC 线程；主线程的 Asio 只等待退出信号并关闭 RPC 服务。
        boost::asio::io_context io_context;
        boost::asio::signal_set signals(io_context, SIGINT, SIGTERM);
        signals.async_wait([&](const boost::system::error_code& error, int) {
            if (!error) server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(1));
        });
        spdlog::info("UUchat StatusServer listening on {}; node lease={}s",
                     address, uuchat::status::NodeDirectory::kLease.count());
        io_context.run();
        // Shutdown 停止接收请求；Wait 返回后才能释放借用目录的 service。
        server->Wait();
    } catch (const std::exception& error) {
        spdlog::critical("Fatal: {}", error.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
