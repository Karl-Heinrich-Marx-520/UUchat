#include "MessageStore.h"

#include "WriteTransaction.h"

#include <boost/mysql/results.hpp>

#include <string>

namespace uuchat::chat::storage {

// Context 构造时准备消息写入与查询语句，之后仅由所属 strand 串行复用。
MessageStore::MessageStore(uuchat::storage::MySqlConnection& connection)
    : connection_(connection) {
    prepare_statements();
}

// 仅在首次连接或重连后的新数据库会话中调用；旧会话的语句句柄不能复用。
void MessageStore::prepare_statements() {
    insert_message_ = connection_.native().prepare_statement(
        "INSERT INTO messages (sender_id, recipient_id, body, request_id) VALUES (?, ?, ?, ?)");
    select_message_request_ = connection_.native().prepare_statement(
        "SELECT id, recipient_id, body FROM messages WHERE sender_id = ? AND request_id = ?");
    select_messages_ = connection_.native().prepare_statement(
        "SELECT id, sender_id, body, DATE_FORMAT(created_at, '%Y-%m-%d %H:%i:%s.%f') "
        "FROM messages WHERE recipient_id = ? AND id > ? ORDER BY id ASC LIMIT ?");
    select_history_ = connection_.native().prepare_statement(
        "SELECT id, sender_id, body, DATE_FORMAT(created_at, '%Y-%m-%d %H:%i:%s.%f') "
        "FROM messages "
        "WHERE ((sender_id = ? AND recipient_id = ?) OR (sender_id = ? AND recipient_id = ?)) "
        "AND (? = 0 OR id < ?) ORDER BY id DESC LIMIT ?");
    select_conversations_ = connection_.native().prepare_statement(
        "SELECT latest.peer_id, u.username, m.id, m.sender_id, m.body, "
        "DATE_FORMAT(m.created_at, '%Y-%m-%d %H:%i:%s.%f') "
        "FROM ("
        "SELECT CASE WHEN sender_id = ? THEN recipient_id ELSE sender_id END AS peer_id, "
        "MAX(id) AS last_message_id FROM messages "
        "WHERE sender_id = ? OR recipient_id = ? GROUP BY peer_id"
        ") AS latest JOIN messages AS m ON m.id = latest.last_message_id "
        "JOIN users AS u ON u.id = latest.peer_id "
        "WHERE (? = 0 OR latest.last_message_id < ?) "
        "ORDER BY latest.last_message_id DESC LIMIT ?");
}

// 相关用户的写入先后提交，无关用户仍可并行；调用方不能在外层再开启事务。
std::optional<SaveMessageResult> MessageStore::save_message(std::int64_t sender_id,
                                                       std::int64_t recipient_id,
                                                       std::string_view text,
                                                       std::string_view request_id) {
    auto& database = connection_.native();
    boost::mysql::results result;
    // 第 1 步：分配自增 ID 之前锁双方，锁一直保留到提交，普通查询仍可读取已提交记录。
    WriteTransaction transaction(connection_);
    if (!transaction.lock_users(sender_id, recipient_id)) {
        return std::nullopt;
    }

    // 第 2 步：锁内查同一发送者的请求；重复请求不能替换原消息内容。
    database.execute(select_message_request_.bind(sender_id, std::string(request_id)), result);
    if (!result.rows().empty()) {
        const auto row = result.rows().front();
        const SaveMessageResult previous{row.at(0).as_int64(), false,
            row.at(1).as_int64() != recipient_id || row.at(2).as_string() != text};
        transaction.commit();
        return previous;
    }

    // 第 3 步：保存 ID 再提交；同一发送者的请求由账号锁和唯一索引共同约束。
    database.execute(insert_message_.bind(sender_id, recipient_id, std::string(text),
                                          std::string(request_id)), result);
    const auto message_id = static_cast<std::int64_t>(result.last_insert_id());
    transaction.commit();
    return SaveMessageResult{message_id, true, false};
}

// 同步执行游标查询，再复制结果；不让 MySQL 的字段视图跨出 results 生命周期。
std::vector<StoredMessage> MessageStore::read_messages(std::int64_t recipient_id,
                                                       std::int64_t after_message_id,
                                                       std::size_t limit) {
    // 第 1 步：三个占位符分别绑定接收方、排他的起点和最多读取的行数。
    boost::mysql::results result;
    connection_.native().execute(
        select_messages_.bind(recipient_id, after_message_id,
                              static_cast<std::uint64_t>(limit)), result);

    // 第 2 步：列顺序与 SELECT 一致；文本和时间复制为拥有数据的 string。
    std::vector<StoredMessage> messages;
    messages.reserve(result.rows().size());
    for (const auto row : result.rows()) {
        messages.push_back({
            row.at(0).as_int64(), row.at(1).as_int64(),
            std::string(row.at(2).as_string()), std::string(row.at(3).as_string()),
        });
    }
    return messages;
}

// 双向条件始终包含认证身份；降序返回最近记录，游标限定下一页只能读取更早的 ID。
std::vector<StoredMessage> MessageStore::read_history(std::int64_t self_id,
                                                     std::int64_t peer_id,
                                                     std::int64_t before_message_id,
                                                     std::size_t limit) {
    // 第 1 步：两组身份对应两个方向，两个游标参数表达“首次”或“严格更早”。
    boost::mysql::results result;
    connection_.native().execute(
        select_history_.bind(self_id, peer_id, peer_id, self_id,
                             before_message_id, before_message_id,
                             static_cast<std::uint64_t>(limit)), result);

    // 第 2 步：复用拥有字段副本的消息类型；对方由查询上下文确定，无需增加表字段。
    std::vector<StoredMessage> messages;
    messages.reserve(result.rows().size());
    for (const auto row : result.rows()) {
        messages.push_back({
            row.at(0).as_int64(), row.at(1).as_int64(),
            std::string(row.at(2).as_string()), std::string(row.at(3).as_string()),
        });
    }
    return messages;
}

// 先选每位对方的真实最新消息，再套游标，避免后页把同一会话的旧消息当成新项。
std::vector<StoredConversation> MessageStore::read_conversations(std::int64_t self_id,
                                                                std::int64_t before_message_id,
                                                                std::size_t limit) {
    // 第 1 步：三个 self_id 分别用于确定对方和限制两个消息方向，不接收客户端身份。
    boost::mysql::results result;
    connection_.native().execute(
        select_conversations_.bind(self_id, self_id, self_id,
                                   before_message_id, before_message_id,
                                   static_cast<std::uint64_t>(limit)), result);

    // 第 2 步：按 SELECT 列序复制资料与最后消息，返回后不依赖 result 的生命周期。
    std::vector<StoredConversation> conversations;
    conversations.reserve(result.rows().size());
    for (const auto row : result.rows()) {
        conversations.push_back({
            row[0].as_int64(), std::string(row[1].as_string()),
            {row[2].as_int64(), row[3].as_int64(),
             std::string(row[4].as_string()), std::string(row[5].as_string())},
        });
    }
    return conversations;
}

} // namespace uuchat::chat::storage
