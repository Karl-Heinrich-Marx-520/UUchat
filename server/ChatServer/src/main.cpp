#include "AsioThreadPool.h"
#include "LogicRouter.h"
#include "Server.h"

#include <boost/asio/signal_set.hpp>

#include <spdlog/spdlog.h>

#include <atomic>
#include <charconv>
#include <cstddef>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <future>
#include <stdexcept>
#include <string_view>
#include <system_error>

// main 持有 I/O 池、Router 和 Server；并发数同时决定逻辑 worker 与独立 Context 的数量。
int main(int argc, char* argv[]) {
    try {
        spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [thread %t] %v");
        spdlog::set_level(spdlog::level::info);

        // 第 1 步：默认使用 14514，也允许传入 1 到 65535 的十进制端口。
        unsigned short port = 14514;
        if (argc > 1) {
            const std::string_view text(argv[1]);
            unsigned int parsed = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
            if (error != std::errc{} || end != text.data() + text.size()
                || parsed == 0 || parsed > 65535) {
                throw std::invalid_argument("port must be an integer between 1 and 65535");
            }
            port = static_cast<unsigned short>(parsed);
        }

        // 可选第 2 个参数指定逻辑并发数；保持原端口参数兼容，默认 2 组。
        std::size_t concurrency = 2;
        if (argc > 2) {
            const std::string_view text(argv[2]);
            const auto [end, error] = std::from_chars(
                text.data(), text.data() + text.size(), concurrency);
            if (error != std::errc{} || end != text.data() + text.size() || concurrency == 0) {
                throw std::invalid_argument("logic concurrency must be a positive integer");
            }
        }

        // 第 2 步：消息、好友申请与凭据存储依赖数据库；密码不放进命令行。
        const auto* mysql_password = std::getenv("UUCHAT_MYSQL_PASSWORD");
        if (!mysql_password || *mysql_password == '\0') {
            throw std::runtime_error("set UUCHAT_MYSQL_PASSWORD before starting ChatServer");
        }
        uuchat::storage::MySqlConfig mysql_config;
        mysql_config.password = mysql_password;

        // 第 3 步：Router 先于 Server 存在；每组 Context 都能执行查询与写入。
        uuchat::chat::AsioThreadPool io_pool(2);
        auto& io_context = io_pool.io_context();
        uuchat::chat::LogicRouter logic_router(concurrency, mysql_config);
        // 可选第 3 个参数指定节点与 Session 目录 RPC 地址，不改变前两个参数的含义。
        const std::string status_address = argc > 3 ? argv[3] : "127.0.0.1:50052";
        uuchat::chat::Server server(io_context, port, logic_router, status_address);
        server.start();

        std::promise<void> exit_signal;
        auto exit_future = exit_signal.get_future();
        std::atomic_bool exit_requested = false;

        boost::asio::signal_set signals(io_context, SIGINT, SIGTERM);
        signals.async_wait([&](const boost::system::error_code& error, int) {
            // 信号回调在 I/O worker 中执行，只提交一次服务退出请求。
            if (!error && !exit_requested.exchange(true)) {
                server.stop();
                exit_signal.set_value();
            }
        });

        // 第 4 步：Server、信号和回调都配置完成后再启动 I/O worker。
        io_pool.start([&] {
            if (!exit_requested.exchange(true)) {
                server.stop();
                exit_signal.set_value();
            }
        });
        spdlog::info(
            "UUchat ChatServer listening on 127.0.0.1:{}; UUID v4 Session IDs; "
            "two I/O threads + {} logic threads/contexts; unified LogicRouter. "
            "Press Ctrl+C to stop.",
            port, logic_router.size());
        exit_future.wait();

        // 第 5 步：释放 work guard，等待关闭和注销任务在两个 I/O worker 中收尾。
        io_pool.stop();
        spdlog::info("I/O workers joined.");

        // 第 6 步：正常路径的在途业务已随 I/O 收尾；作用域结束时 Router 析构回收逻辑池。
        spdlog::info("ChatServer I/O stopped; logic workers will join during Router destruction.");
        io_pool.rethrow_if_error();
    } catch (const std::exception& error) {
        spdlog::critical("Fatal: {}", error.what());
        std::cerr << "Fatal: " << error.what() << '\n';
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
