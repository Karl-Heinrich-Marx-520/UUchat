#include "FriendStore.h"

#include "WriteTransaction.h"

#include <boost/mysql/results.hpp>

#include <algorithm>
#include <utility>

namespace uuchat::chat::storage {

namespace {
// 复制查询列为独立记录；提交与分页查询使用相同列顺序。
StoredFriendRequest copy_request(boost::mysql::row_view row) {
    return {
        row.at(0).as_int64(), row.at(1).as_int64(),
        std::string(row.at(2).as_string()), std::string(row.at(3).as_string()),
        std::string(row.at(4).as_string()), std::string(row.at(5).as_string()),
        row.at(6).as_int64(), std::string(row.at(7).as_string()),
    };
}
} // namespace

// 构造阶段只准备语句；好友业务与消息业务复用同一条连接。
FriendStore::FriendStore(uuchat::storage::MySqlConnection& connection)
    : connection_(connection) {
    prepare_statements();
}

// 仅在首次连接或重连后的新数据库会话中调用；旧会话的语句句柄不能复用。
void FriendStore::prepare_statements() {
    find_request_ = connection_.native().prepare_statement(
        "SELECT r.id, r.requester_id, u.username, r.greeting, r.status, "
        "DATE_FORMAT(r.created_at, '%Y-%m-%d %H:%i:%s.%f'), r.recipient_id, v.username "
        "FROM friend_requests AS r JOIN users AS u ON u.id = r.requester_id "
        "JOIN users AS v ON v.id = r.recipient_id "
        "WHERE r.requester_id = ? AND r.recipient_id = ?");
    insert_request_ = connection_.native().prepare_statement(
        "INSERT INTO friend_requests (requester_id, recipient_id, greeting) VALUES (?, ?, ?)");
    select_requests_ = connection_.native().prepare_statement(
        "SELECT r.id, r.requester_id, u.username, r.greeting, r.status, "
        "DATE_FORMAT(r.created_at, '%Y-%m-%d %H:%i:%s.%f'), r.recipient_id, v.username "
        "FROM friend_requests AS r JOIN users AS u ON u.id = r.requester_id "
        "JOIN users AS v ON v.id = r.recipient_id "
        "WHERE (r.recipient_id = ? OR r.requester_id = ?) AND r.id > ? ORDER BY r.id ASC LIMIT ?");
    find_received_request_ = connection_.native().prepare_statement(
        "SELECT r.id, r.requester_id, u.username, r.greeting, r.status, "
        "DATE_FORMAT(r.created_at, '%Y-%m-%d %H:%i:%s.%f'), r.recipient_id, v.username "
        "FROM friend_requests AS r JOIN users AS u ON u.id = r.requester_id "
        "JOIN users AS v ON v.id = r.recipient_id "
        "WHERE r.recipient_id = ? AND r.id = ?");
    lock_received_request_ = connection_.native().prepare_statement(
        "SELECT r.id, r.requester_id, u.username, r.greeting, r.status, "
        "DATE_FORMAT(r.created_at, '%Y-%m-%d %H:%i:%s.%f'), r.recipient_id, v.username "
        "FROM friend_requests AS r JOIN users AS u ON u.id = r.requester_id "
        "JOIN users AS v ON v.id = r.recipient_id "
        "WHERE r.recipient_id = ? AND r.id = ? FOR UPDATE OF r");
    update_request_ = connection_.native().prepare_statement(
        "UPDATE friend_requests SET status = ? WHERE id = ? AND recipient_id = ?");
    insert_friendship_ = connection_.native().prepare_statement(
        "INSERT INTO friendships (user_low_id, user_high_id) VALUES (?, ?) "
        "ON DUPLICATE KEY UPDATE user_low_id = user_low_id");
    select_friends_ = connection_.native().prepare_statement(
        "SELECT f.peer_id, u.username, DATE_FORMAT(f.created_at, '%Y-%m-%d %H:%i:%s.%f') "
        "FROM ("
        "SELECT user_high_id AS peer_id, created_at FROM friendships "
        "WHERE user_low_id = ? AND user_high_id > ? "
        "UNION ALL "
        "SELECT user_low_id AS peer_id, created_at FROM friendships "
        "WHERE user_high_id = ? AND user_low_id > ?"
        ") AS f JOIN users AS u ON u.id = f.peer_id ORDER BY f.peer_id ASC LIMIT ?");
}

// 双方账号作为跨连接协调行；相同用户参与的申请先后提交，不依赖单个逻辑线程。
std::optional<FriendRequestResult> FriendStore::submit_request(std::int64_t requester_id,
                                                                std::int64_t recipient_id,
                                                                std::string_view greeting) {
    auto& database = connection_.native();
    boost::mysql::results result;

    // 第 1 步：先锁双方再查申请；等待前一个提交后才开始本事务的普通读取。
    WriteTransaction transaction(connection_);
    if (!transaction.lock_users(requester_id, recipient_id)) {
        return std::nullopt;
    }

    // 第 2 步：同方向已有申请时直接复用，不覆盖验证消息，也不重置其状态。
    database.execute(find_request_.bind(requester_id, recipient_id), result);
    if (!result.rows().empty()) {
        auto application = copy_request(result.rows().front());
        transaction.commit();
        return FriendRequestResult{std::move(application), false};
    }

    // 第 3 步：锁内分配 ID 并回查；提交成功后 created 才能用于生成一次新申请通知。
    database.execute(insert_request_.bind(requester_id, recipient_id, std::string(greeting)), result);
    // 读取数据库生成的时间和当前用户名，不用客户端输入拼一条通知。
    database.execute(find_request_.bind(requester_id, recipient_id), result);
    auto application = copy_request(result.rows().front());
    transaction.commit();
    return FriendRequestResult{std::move(application), true};
}

// 只读取本人参与的申请，关联双方当前用户名；离线期间的处理结果也能恢复。
std::vector<StoredFriendRequest> FriendStore::read_requests(std::int64_t user_id,
                                                           std::int64_t after_application_id,
                                                           std::size_t limit) {
    // 第 1 步：在共用连接同步执行，按申请 ID 而非申请人 ID 决定分页位置。
    boost::mysql::results result;
    connection_.native().execute(
        select_requests_.bind(user_id, user_id, after_application_id,
                              static_cast<std::uint64_t>(limit)), result);

    // 第 2 步：按 SELECT 列顺序复制字段，返回值不借用 result 的字符串视图。
    std::vector<StoredFriendRequest> applications;
    applications.reserve(result.rows().size());
    for (const auto row : result.rows()) {
        applications.push_back(copy_request(row));
    }
    return applications;
}

// 双方共用一行关系；两个互斥方向各取对方，再统一排序和限条数。
std::vector<StoredFriend> FriendStore::read_friends(std::int64_t user_id,
                                                  std::int64_t after_peer_id,
                                                  std::size_t limit) {
    // 第 1 步：同一认证身份与游标绑定两次，覆盖自己位于低 ID 和高 ID 的两种情况。
    boost::mysql::results result;
    connection_.native().execute(
        select_friends_.bind(user_id, after_peer_id, user_id, after_peer_id,
                            static_cast<std::uint64_t>(limit)), result);

    // 第 2 步：复制查询结果，允许后续复用共用连接而不影响已返回的数据。
    std::vector<StoredFriend> friends;
    friends.reserve(result.rows().size());
    for (const auto row : result.rows()) {
        friends.push_back({row.at(0).as_int64(), std::string(row.at(1).as_string()),
                           std::string(row.at(2).as_string())});
    }
    return friends;
}

// 先锁账号、后锁申请，避免与提交申请的锁顺序相反；终态判断必须使用事务内的锁定重读。
std::optional<FriendDecisionResult> FriendStore::decide_request(std::int64_t recipient_id,
                                                              std::int64_t application_id,
                                                              bool accept) {
    auto& database = connection_.native();
    boost::mysql::results result;
    // 第 1 步：事务外只定位有权限处理的双方，不用此次状态快照决定是否更新。
    database.execute(find_received_request_.bind(recipient_id, application_id), result);
    if (result.rows().empty()) return std::nullopt;
    const auto requester_id = result.rows().front().at(1).as_int64();

    // 第 2 步：按统一顺序锁双方，再锁定重读最新状态，等待者不会沿用 pending 旧快照。
    WriteTransaction transaction(connection_);
    if (!transaction.lock_users(requester_id, recipient_id)) {
        return std::nullopt;
    }
    database.execute(lock_received_request_.bind(recipient_id, application_id), result);
    if (result.rows().empty()) return std::nullopt;
    auto application = copy_request(result.rows().front());
    if (application.status != "pending") {
        transaction.commit();
        return FriendDecisionResult{std::move(application), false};
    }

    // 第 3 步：状态修改与好友关系一起提交，失败由事务对象回滚，不产生 changed=true。
    application.status = accept ? "accepted" : "rejected";
    database.execute(update_request_.bind(application.status, application_id, recipient_id), result);
    if (accept) {
        const auto low = std::min(recipient_id, application.requester_id);
        const auto high = std::max(recipient_id, application.requester_id);
        database.execute(insert_friendship_.bind(low, high), result);
    }
    transaction.commit();
    return FriendDecisionResult{std::move(application), true};
}

} // namespace uuchat::chat::storage
