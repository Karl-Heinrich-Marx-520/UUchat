#include "Server.h"

#include "HttpConnection.h"

#include <iostream>
#include <utility>

namespace uuchat::gate {

namespace asio = boost::asio;
namespace beast = boost::beast;
using tcp = asio::ip::tcp;

// 创建监听器并绑定 IPv4 地址；失败时让异常交给 main 统一处理。
Server::Server(asio::io_context& io_context,
               unsigned short port,
               std::string varify_server_address,
               const storage::MySqlConfig& mysql_config,
               std::string status_server_address)
    : io_context_(io_context),
      acceptor_(io_context, tcp::endpoint(tcp::v4(), port)),
      logic_system_(std::move(varify_server_address), mysql_config,
                    std::move(status_server_address)) {}

// 启动持续的异步 accept 循环。
void Server::start() {
    accept_next();
}

// 关闭监听器，使尚未到达的客户端不再建立新连接。
void Server::stop() {
    if (stopped_) {
        return;
    }

    stopped_ = true;
    beast::error_code ignored;
    acceptor_.close(ignored);
}

// 接收一个 socket，交给 HttpConnection 管理，然后继续监听下一连接。
void Server::accept_next() {
    if (stopped_) {
        return;
    }

    acceptor_.async_accept(
        [self = shared_from_this()](beast::error_code error, tcp::socket socket) {
            // 第 1 步：成功接收的 socket 交给独立 HttpConnection 管理。
            if (!error) {
                std::make_shared<HttpConnection>(std::move(socket), self->logic_system_)->start();
            } else if (error != asio::error::operation_aborted) {
                // 第 2 步：关闭监听器产生 operation_aborted，其他错误才记录日志。
                std::cerr << "Accept failed: " << error.message() << '\n';
            }

            // 第 3 步：只要不是停止流程，就继续等待下一个连接。
            if (error != asio::error::operation_aborted) {
                self->accept_next();
            }
        });
}

} // namespace uuchat::gate
