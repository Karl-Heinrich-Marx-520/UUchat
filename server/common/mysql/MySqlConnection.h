#pragma once

#include <boost/asio/io_context.hpp>
#include <boost/mysql/any_connection.hpp>

#include <cstdint>
#include <string>

namespace uuchat::storage {

// 密码由调用方从本地环境取得，不在源码中保存开发凭据。
struct MySqlConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 3306;
    std::string username = "uuchat_dev";
    std::string password;
    std::string database = "uuchat";
};

// 一个对象独占一条同步连接；调用方负责串行使用，不并发执行连接操作。
class MySqlConnection final {
public:
    // 构造时连接并选择数据库；连接失败交给程序入口报告。
    explicit MySqlConnection(const MySqlConfig& config);

    // 用原配置重新建立数据库会话；调用方须串行执行并重建旧会话的预处理语句。
    void reconnect();

    // 不复制连接所有权，也不把同一连接交给多个线程并发执行命令。
    MySqlConnection(const MySqlConnection&) = delete;
    MySqlConnection& operator=(const MySqlConnection&) = delete;

    // SQL 调用复用这一条连接；返回的引用不得超过本对象的生命周期。
    boost::mysql::any_connection& native() noexcept;

private:
    MySqlConfig config_;
    // 按声明顺序构造、逆序析构，连接始终比执行上下文先释放。
    boost::asio::io_context context_;
    boost::mysql::any_connection connection_;
};

} // namespace uuchat::storage
