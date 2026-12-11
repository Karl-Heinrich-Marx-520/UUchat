#pragma once

#include "MySqlConnection.h"

#include <boost/mysql/statement.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uuchat::chat::storage {

// 拥有查询字段的副本，局部 MySQL results 销毁后仍可用于生成响应。
struct StoredMessage {
    std::int64_t id;
    std::int64_t sender_id;
    std::string text;
    std::string created_at;
};

// 一位聊天对象只对应一项；复用完整的最后消息，所有字符串均拥有数据。
struct StoredConversation {
    std::int64_t peer_id;
    std::string username;
    StoredMessage last_message;
};

// created 区分首次保存与重复确认；conflict 表示同一个请求 ID 对应不同内容。
struct SaveMessageResult {
    std::int64_t id;
    bool created;
    bool conflict;
};

// 由 LogicContext 拥有；业务方法只在所属 Context 的 strand 内串行调用。
class MessageStore final {
public:
    // 借用 LogicContext 已连接的 MySQL 并准备语句；连接必须比本对象活得久。
    explicit MessageStore(uuchat::storage::MySqlConnection& connection);

    // 所属 Context 重连后重新准备全部语句；准备完成前不能执行本组业务。
    void prepare_statements();

    // 事务内按 ID 顺序锁双方账号后插入，保持同接收人/同私聊的 ID 与提交顺序一致。
    // 接收方不存在时返回空值；成功提交后返回数据库分配的消息 ID。
    std::optional<SaveMessageResult> save_message(std::int64_t sender_id,
                                             std::int64_t recipient_id,
                                             std::string_view text,
                                             std::string_view request_id);

    // 按 ID 升序读取；调用方传入已认证的接收方、非负游标和有界数量，不删除消息。
    std::vector<StoredMessage> read_messages(std::int64_t recipient_id,
                                             std::int64_t after_message_id,
                                             std::size_t limit);

    // 只读 self_id 与 peer_id 的双方消息，按 ID 降序返回；before 为 0 时从最新开始。
    // 调用方提供认证身份、非负游标和有界数量；不删除消息或标记已读。
    std::vector<StoredMessage> read_history(std::int64_t self_id, std::int64_t peer_id,
                                           std::int64_t before_message_id, std::size_t limit);

    // 从双方消息汇总最近会话，再按最后消息 ID 降序分页；0 表示从最新开始。
    // self_id 必须来自认证身份；读取不标记已读或更改好友关系。
    std::vector<StoredConversation> read_conversations(std::int64_t self_id,
                                                       std::int64_t before_message_id,
                                                       std::size_t limit);

private:
    // 连接由 LogicContext 拥有，语句由本对象持有；业务访问共用该 Context 的 strand。
    uuchat::storage::MySqlConnection& connection_;
    boost::mysql::statement insert_message_;
    boost::mysql::statement select_message_request_;
    boost::mysql::statement select_messages_;
    boost::mysql::statement select_history_;
    boost::mysql::statement select_conversations_;
};

} // namespace uuchat::chat::storage
