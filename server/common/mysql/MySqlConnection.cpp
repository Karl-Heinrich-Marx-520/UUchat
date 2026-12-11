#include "MySqlConnection.h"

#include <boost/mysql/connect_params.hpp>

namespace uuchat::storage {

// 同步 connect 完成 TCP、TLS 和数据库认证，本单元不启动额外 I/O 线程。
MySqlConnection::MySqlConnection(const MySqlConfig& config)
    : config_(config), connection_(context_) {
    reconnect();
}

// connect 会先关闭原传输连接；不尝试恢复旧事务或自动重放任何 SQL。
void MySqlConnection::reconnect() {
    boost::mysql::connect_params params;
    params.server_address.emplace_host_and_port(config_.host, config_.port);
    params.username = config_.username;
    params.password = config_.password;
    params.database = config_.database;
    // 本地实例使用自动生成的开发证书；要求 TLS，但尚未配置 CA 身份校验。
    params.ssl = boost::mysql::ssl_mode::require;
    connection_.connect(params);
}

// 返回底层连接以保留可直接阅读的 SQL 流程，暂不增加 DAO 或通用查询框架。
boost::mysql::any_connection& MySqlConnection::native() noexcept {
    return connection_;
}

} // namespace uuchat::storage
