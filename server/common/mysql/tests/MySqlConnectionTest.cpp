#include "MySqlConnection.h"

#include <boost/mysql/blob.hpp>
#include <boost/mysql/error_with_diagnostics.hpp>
#include <boost/mysql/results.hpp>
#include <boost/mysql/statement.hpp>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

// 对已建好的 users 表验证一次事务内写入和查询；不注册业务账号。
int main() {
    try {
        // 第 1 步：只从环境取密码，再由连接对象持有上下文与数据库连接。
        const auto* password = std::getenv("UUCHAT_MYSQL_PASSWORD");
        if (!password || *password == '\0') {
            throw std::runtime_error("set UUCHAT_MYSQL_PASSWORD before running");
        }
        uuchat::storage::MySqlConfig config;
        config.password = password;
        uuchat::storage::MySqlConnection connection(config);
        auto& database = connection.native();
        boost::mysql::results result;

        // 第 2 步：用二进制测试材料验证 BINARY 字段，不把它当作真实密码派生值。
        // 同步 execute 返回时结果已完整到达，参数只需在这次调用期间有效。
        const std::string username = "unit06_probe";
        const std::string email;
        boost::mysql::blob salt(16, 0x1a);
        boost::mysql::blob digest(32, 0x5b);
        salt.front() = 0;
        digest.back() = 0xff;
        const std::uint64_t iterations = 600000;
        database.execute("START TRANSACTION", result);
        const auto insert = database.prepare_statement(
            "INSERT INTO users "
            "(username, email, password_salt, password_digest, password_iterations) "
            "VALUES (?, ?, ?, ?, ?)");
        database.execute(insert.bind(username, email, salt, digest, iterations), result);
        const auto id = result.last_insert_id();

        // 第 3 步：按数据库生成的 ID 查询，results 拥有返回行和二进制字段。
        const auto select = database.prepare_statement(
            "SELECT id, username, email, password_salt, password_digest, password_iterations "
            "FROM users WHERE id = ?");
        database.execute(select.bind(id), result);
        if (result.rows().size() != 1) {
            throw std::runtime_error("inserted user was not found");
        }
        const auto row = result.rows().front();
        const auto stored_salt = row.at(3).as_blob();
        const auto stored_digest = row.at(4).as_blob();
        if (row.at(0).as_int64() != static_cast<std::int64_t>(id)
            || row.at(1).as_string() != username || row.at(2).as_string() != email
            || !std::equal(stored_salt.begin(), stored_salt.end(), salt.begin(), salt.end())
            || !std::equal(stored_digest.begin(), stored_digest.end(), digest.begin(), digest.end())
            || row.at(5).as_uint64() != iterations) {
            throw std::runtime_error("user fields did not round-trip");
        }

        // 第 4 步：回滚并确认行已消失，关闭连接也会释放服务器上的预处理语句。
        // 中途异常时对象析构会关闭连接，InnoDB 随之回滚尚未提交的事务。
        database.execute("ROLLBACK", result);
        database.execute(select.bind(id), result);
        if (!result.rows().empty()) {
            throw std::runtime_error("probe row remained after rollback");
        }
        database.close();
        std::cout << "MySQL connection, prepared INSERT/SELECT and binary fields verified; "
                  << "probe id=" << id << " rolled back.\n";
        return 0;
    } catch (const boost::mysql::error_with_diagnostics& error) {
        std::cerr << "MySQL error: " << error.what() << '\n'
                  << error.get_diagnostics().server_message() << '\n';
        return 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
