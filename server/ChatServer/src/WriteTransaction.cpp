#include "WriteTransaction.h"

#include <boost/mysql/results.hpp>
#include <boost/mysql/with_params.hpp>

#include <algorithm>

namespace uuchat::chat::storage {

// 先开始事务，再由调用方获取协调行锁和访问业务表。
WriteTransaction::WriteTransaction(uuchat::storage::MySqlConnection& connection)
    : connection_(connection) {
    boost::mysql::results result;
    connection_.native().execute("START TRANSACTION", result);
}

// 成功提交后不再操作连接；其他路径统一释放事务，保留原业务异常。
WriteTransaction::~WriteTransaction() {
    if (!committed_) {
        boost::mysql::results result;
        boost::mysql::diagnostics diagnostics;
        boost::system::error_code error;
        auto& database = connection_.native();
        database.execute("ROLLBACK", result, error, diagnostics);
        if (error) {
            database.close(error, diagnostics);
        }
    }
}

// 固定顺序避免双方反向请求形成相反的账号锁顺序；发给自己只锁一次。
bool WriteTransaction::lock_users(std::int64_t first_id, std::int64_t second_id) {
    const auto [low, high] = std::minmax(first_id, second_id);
    boost::mysql::results result;
    auto& database = connection_.native();
    // 固定参数化 SQL 归事务类所有，不为每次事务创建服务端预处理句柄。
    constexpr const char* lock_user = "SELECT id FROM users WHERE id = {} FOR UPDATE";
    database.execute(boost::mysql::with_params(lock_user, low), result);
    if (result.rows().empty()) {
        return false;
    }
    if (low != high) {
        database.execute(boost::mysql::with_params(lock_user, high), result);
        if (result.rows().empty()) {
            return false;
        }
    }
    return true;
}

// 失败仍由析构尝试回滚，不能把失败的 COMMIT 当作业务成功。
void WriteTransaction::commit() {
    boost::mysql::results result;
    connection_.native().execute("COMMIT", result);
    committed_ = true;
}

} // namespace uuchat::chat::storage
