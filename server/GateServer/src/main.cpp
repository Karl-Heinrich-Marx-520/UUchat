#include "Server.h"

#include <boost/asio/signal_set.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

// 读取可执行文件旁的目录地址；省略配置时仍访问默认 StatusServer，不回退静态节点。
std::string load_status_address(const std::filesystem::path& executable_path) {
    namespace pt = boost::property_tree;
    const auto config_path = std::filesystem::absolute(executable_path).parent_path() / "config.ini";
    if (!std::filesystem::exists(config_path)) return "127.0.0.1:50052";
    pt::ptree config;
    pt::ini_parser::read_ini(config_path.string(), config);
    return config.get<std::string>("StatusServer.address", "127.0.0.1:50052");
}

} // namespace

// 启动 GateServer，并把系统信号转换为事件循环的停止动作。
int main(int argc, char* argv[]) {
    // 第 1 步：读取 HTTP 端口，未提供时使用开发默认值。
    unsigned short port = 8080;
    if (argc >= 2) {
        const auto parsed = std::strtoul(argv[1], nullptr, 10);
        if (parsed == 0 || parsed > 65535) {
            throw std::invalid_argument("port must be between 1 and 65535");
        }
        port = static_cast<unsigned short>(parsed);
    }

    // 第 2 步：从环境取得 MySQL 应用密码；存储连接在接受 HTTP 请求之前建立。
    try {
        const auto* password = std::getenv("UUCHAT_MYSQL_PASSWORD");
        if (!password || *password == '\0') {
            throw std::runtime_error("set UUCHAT_MYSQL_PASSWORD before starting GateServer");
        }
        uuchat::storage::MySqlConfig mysql_config;
        mysql_config.password = password;
        boost::asio::io_context io_context;
        auto status_address = load_status_address(argv[0]);
        auto server = std::make_shared<uuchat::gate::Server>(
            io_context, port,
            std::string(uuchat::gate::kVarifyServerAddress), mysql_config,
            std::move(status_address));
        server->start();

        boost::asio::signal_set signals(io_context, SIGINT, SIGTERM);
        signals.async_wait([server, &io_context](const boost::system::error_code& error, int) {
            if (!error) {
                server->stop();
                io_context.stop();
            }
        });

        // 第 3 步：启动单线程事件循环，直到收到退出信号或发生致命异常。
        std::cout << "UUchat GateServer listening on http://127.0.0.1:" << port << '\n';
        std::cout << "Endpoints: GET /health, POST /register, POST /login, POST /get_varifycode, "
                     "POST /verify_varifycode\n";
        io_context.run();
    } catch (const std::exception& error) {
        std::cerr << "Fatal: " << error.what() << '\n';
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}

