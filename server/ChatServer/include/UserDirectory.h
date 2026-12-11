#pragma once

#include "MySqlConnection.h"

#include <boost/mysql/statement.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uuchat::chat::storage {

// 搜索结果只包含公开身份字段，拥有字符串，不借用数据库结果内存。
struct PublicUser {
    std::int64_t user_id;
    std::string username;
};

// 借用所属 Context 的连接；只能在该 Context 的 strand 中同步查询。
class UserDirectory final {
public:
    // 连接必须先建立且活得更久；启动时准备两个唯一键的精确查询。
    explicit UserDirectory(uuchat::storage::MySqlConnection& connection);

    // 所属 Context 重连后重新准备全部语句；准备完成前不能执行本组业务。
    void prepare_statements();

    // 查正整数 ID；不存在返回 nullopt，数据库错误交给业务边界转换。
    std::optional<PublicUser> find_by_id(std::int64_t user_id);
    // 按数据库的大小写敏感规则查询完整用户名，不将数字用户名解释为 ID。
    std::optional<PublicUser> find_by_username(std::string_view username);

private:
    uuchat::storage::MySqlConnection& connection_;
    boost::mysql::statement select_id_;
    boost::mysql::statement select_username_;
};

} // namespace uuchat::chat::storage
