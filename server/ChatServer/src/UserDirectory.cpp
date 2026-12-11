#include "UserDirectory.h"

#include <boost/mysql/results.hpp>

namespace uuchat::chat::storage {

namespace {
// 在 results 销毁前复制公开字段，空结果与数据库异常保持不同语义。
std::optional<PublicUser> copy_user(const boost::mysql::results& result) {
    if (result.rows().empty()) return std::nullopt;
    const auto row = result.rows().front();
    return PublicUser{row[0].as_int64(), std::string(row[1].as_string())};
}
}

// 只选择公开字段；查询使用占位符，不将客户端字符串拼进 SQL。
UserDirectory::UserDirectory(uuchat::storage::MySqlConnection& connection)
    : connection_(connection) {
    prepare_statements();
}

// 仅在首次连接或重连后的新数据库会话中调用；旧会话的语句句柄不能复用。
void UserDirectory::prepare_statements() {
    select_id_ = connection_.native().prepare_statement(
        "SELECT id, username FROM users WHERE id = ?");
    select_username_ = connection_.native().prepare_statement(
        "SELECT id, username FROM users WHERE username = ?");
}

// 同步读取主键；返回值不依赖本次 result 的生命周期。
std::optional<PublicUser> UserDirectory::find_by_id(std::int64_t user_id) {
    boost::mysql::results result;
    connection_.native().execute(select_id_.bind(user_id), result);
    return copy_user(result);
}

// 绑定原始用户名；相等比较使用 users 表的二进制排序规则。
std::optional<PublicUser> UserDirectory::find_by_username(std::string_view username) {
    boost::mysql::results result;
    connection_.native().execute(select_username_.bind(std::string(username)), result);
    return copy_user(result);
}

} // namespace uuchat::chat::storage
