#pragma once

#include "MySqlConnection.h"

#include <boost/mysql/statement.hpp>
#include <boost/system/error_code.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uuchat::gate {

// 当前固定使用 PBKDF2-HMAC-SHA256；保存参数和结果，不保存明文密码。
struct PasswordHash {
    std::array<unsigned char, 16> salt;
    std::array<unsigned char, 32> digest;
    std::uint64_t iterations = 600000;
};

struct UserRecord {
    std::int64_t id;
    std::string username;
    std::string email;
    PasswordHash password_hash;
};

// 由 LogicSystem 拥有；一条同步连接与两条预处理语句仅由 GateServer 单个 I/O 线程使用。
class UserStore final {
public:
    // 连接已有的 users 表并准备注册、查询语句。
    explicit UserStore(const storage::MySqlConfig& config);

    // HTTP 账号路由捕获 SQL 错误后调用；致命错误使后续访问重建连接。
    void note_storage_error(const boost::system::error_code& error);

    // 输入须由 HTTP 层校验；MySQL 分配 ID，重复账号返回空值，其他存储错误继续抛出。
    std::optional<std::int64_t> register_user(std::string username,
                                             std::string_view password,
                                             std::string email);

    // 查询并复制成拥有数据的记录；未找到返回空值，不返回局部 results 中的视图。
    std::optional<UserRecord> find_user(const std::string& username);

    // 复用记录中的盐和迭代次数校验密码；账号不存在或不匹配均返回空值。
    std::optional<std::int64_t> authenticate(const std::string& username,
                                             std::string_view password);

private:
    // 首次连接及重连后共用；两条语句都准备成功后才开放业务。
    void prepare_statements();
    // 仅账号存储访问触发恢复；失败时保持未就绪并向 HTTP 边界抛出。
    void ensure_ready();
    // 先建立连接，再准备语句；语句句柄只用于创建它们的这条连接。
    storage::MySqlConnection connection_;
    boost::mysql::statement insert_user_;
    boost::mysql::statement select_user_;
    bool database_ready_ = true;
};

} // namespace uuchat::gate
