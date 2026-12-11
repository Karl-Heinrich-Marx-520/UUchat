#pragma once

#include "MySqlConnection.h"

#include <cstdint>

namespace uuchat::chat::storage {

// 借用本次业务连接；提交前一直持有行锁，提前返回或异常时回滚，不允许嵌套事务。
class WriteTransaction final {
public:
    // 开始事务；connection 必须由当前业务独占，并活到本对象销毁。
    explicit WriteTransaction(uuchat::storage::MySqlConnection& connection);

    // 未提交时回滚；回滚失败则关闭连接，避免下一条业务继承未结束的事务。
    ~WriteTransaction();

    WriteTransaction(const WriteTransaction&) = delete;
    WriteTransaction& operator=(const WriteTransaction&) = delete;

    // 内部按主键 SELECT ... FOR UPDATE，按 ID 升序锁双方，任一不存在返回 false。
    bool lock_users(std::int64_t first_id, std::int64_t second_id);

    // 只有 COMMIT 成功才解除析构回滚；业务成功结果必须在此之后返回。
    void commit();

private:
    uuchat::storage::MySqlConnection& connection_;
    bool committed_ = false;
};

} // namespace uuchat::chat::storage
