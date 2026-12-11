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

// 申请列表的一条记录；字段拥有副本，可在局部 MySQL results 释放后序列化。
struct StoredFriendRequest {
    std::int64_t id;
    std::int64_t requester_id;
    std::string username; // 申请人用户名；序列化时按查看人选择展示哪一方。
    std::string greeting;
    std::string status;
    std::string created_at;
    std::int64_t recipient_id;
    std::string recipient_username;
};

// 提交返回数据库原记录；仅首次插入产生在线通知。
struct FriendRequestResult {
    StoredFriendRequest application;
    bool created;
};

// changed 只在本次事务首次提交终态时为真，重试只确认，不重复广播。
struct FriendDecisionResult {
    StoredFriendRequest application;
    bool changed;
};

// 好友关系转换成查看人的对方；字符串拥有副本，不借用数据库结果。
struct StoredFriend {
    std::int64_t peer_id;
    std::string username;
    std::string created_at;
};

// 借用 LogicContext 的同步连接；所有业务调用均在该 Context 的 strand 内串行执行。
class FriendStore final {
public:
    // LogicContext 先连接数据库，再准备本对象语句，并保证连接比本对象活得久。
    explicit FriendStore(uuchat::storage::MySqlConnection& connection);

    // 所属 Context 重连后重新准备全部语句；准备完成前不能执行本组业务。
    void prepare_statements();

    // 调用方提供认证申请人、不同的正整数接收人和已限长的验证消息。
    // 事务内先锁双方账号再查询或插入，保证多连接重复提交和双方申请游标的顺序。
    // 目标不存在返回空；重复申请返回原记录且不修改验证消息，不建立好友关系。
    std::optional<FriendRequestResult> submit_request(std::int64_t requester_id,
                                                       std::int64_t recipient_id,
                                                       std::string_view greeting);

    // 本人取认证身份，按 ID 升序读取发出和收到的申请；读取不修改状态。
    std::vector<StoredFriendRequest> read_requests(std::int64_t user_id,
                                                  std::int64_t after_application_id,
                                                  std::size_t limit);

    // 身份取自 Session；对方 ID 严格递增，读取不改变好友关系。
    std::vector<StoredFriend> read_friends(std::int64_t user_id,
                                          std::int64_t after_peer_id, std::size_t limit);

    // 处理人取认证身份；不存在或不属于本人返回空，已处理则返回原状态。
    // 先定位双方，再在事务中锁账号并锁定重读申请；只有首次终态提交返回 changed=true。
    // pending 的状态更新与可选好友关系写入同一事务，SQL 失败先回滚再抛给业务边界。
    std::optional<FriendDecisionResult> decide_request(std::int64_t recipient_id,
                                                     std::int64_t application_id, bool accept);

private:
    uuchat::storage::MySqlConnection& connection_;
    boost::mysql::statement find_request_;
    boost::mysql::statement insert_request_;
    boost::mysql::statement select_requests_;
    boost::mysql::statement find_received_request_;
    boost::mysql::statement lock_received_request_;
    boost::mysql::statement update_request_;
    boost::mysql::statement insert_friendship_;
    boost::mysql::statement select_friends_;
};

} // namespace uuchat::chat::storage
