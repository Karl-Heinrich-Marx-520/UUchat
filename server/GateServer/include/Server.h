#pragma once

#include "LogicSystem.h"

#include <boost/asio.hpp>

#include <memory>
#include <string>

namespace uuchat::gate {

// 监听 TCP 端口，并为每个连接创建一个 HttpConnection。
class Server final : public std::enable_shared_from_this<Server> {
public:
    // 创建监听器与业务存储；配置只在构造期间读取，端口或存储初始化失败时抛出异常。
    Server(boost::asio::io_context& io_context,
           unsigned short port,
           std::string varify_server_address,
           const storage::MySqlConfig& mysql_config,
           std::string status_server_address);

    // 开始异步接受客户端连接。
    void start();

    // 关闭监听器，使后续连接不再进入服务器。
    void stop();

private:
    // 发起下一次异步 accept，形成持续监听循环。
    void accept_next();

    boost::asio::io_context& io_context_;
    boost::asio::ip::tcp::acceptor acceptor_;
    LogicSystem logic_system_;
    bool stopped_ = false;
};

} // namespace uuchat::gate
