#pragma once

#include "MessageProtocol.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace uuchat::auth { class TokenStore; }
namespace uuchat::chat::storage { class MessageStore; class FriendStore; class UserDirectory; }

namespace uuchat::chat::business {

// TCP 业务编号，与 HTTP 客户端的请求编号分开维护。
inline constexpr protocol::MessageId kEchoRequest = 2001;
inline constexpr protocol::MessageId kEchoResponse = 2002;
inline constexpr protocol::MessageId kAuthenticateRequest = 2011;
inline constexpr protocol::MessageId kAuthenticateResponse = 2012;
inline constexpr protocol::MessageId kErrorResponse = 2099;
inline constexpr protocol::MessageId kSendMessageRequest = 2021;
inline constexpr protocol::MessageId kSendMessageResponse = 2022;
inline constexpr protocol::MessageId kMessageNotification = 2023;
inline constexpr protocol::MessageId kReadMessagesRequest = 2031;
inline constexpr protocol::MessageId kReadMessagesResponse = 2032;
inline constexpr protocol::MessageId kReadHistoryRequest = 2041;
inline constexpr protocol::MessageId kReadHistoryResponse = 2042;
inline constexpr protocol::MessageId kSubmitFriendRequest = 2051;
inline constexpr protocol::MessageId kSubmitFriendResponse = 2052;
inline constexpr protocol::MessageId kFriendRequestNotification = 2053;
inline constexpr protocol::MessageId kReadFriendRequests = 2061;
inline constexpr protocol::MessageId kReadFriendResponse = 2062;
inline constexpr protocol::MessageId kDecideFriendRequest = 2071;
inline constexpr protocol::MessageId kDecideFriendResponse = 2072;
inline constexpr protocol::MessageId kFriendDecisionNotification = 2073;
inline constexpr protocol::MessageId kReadFriendsRequest = 2081;
inline constexpr protocol::MessageId kReadFriendsResponse = 2082;
inline constexpr protocol::MessageId kSearchUserRequest = 2101;
inline constexpr protocol::MessageId kSearchUserResponse = 2102;
inline constexpr protocol::MessageId kReadConversationsRequest = 2111;
inline constexpr protocol::MessageId kReadConversationsResponse = 2112;

enum class ErrorCode {
    invalid_json = 1001,
    invalid_payload = 1002,
    unknown_message = 1003,
    response_too_large = 1004,
    authentication_required = 1005,
    invalid_token = 1006,
    already_authenticated = 1007,
    authentication_unavailable = 1008,
    message_storage_unavailable = 1009,
    recipient_not_found = 1010,
    friend_storage_unavailable = 1011,
    friend_request_not_found = 1012,
    friend_request_conflict = 1013,
    user_directory_unavailable = 1014,
    message_request_conflict = 1015,
};

// 已保存业务的一次在线通知动作；拥有帧数据，不持有 Session 或在线索引。
struct PendingDelivery {
    // 在线路由目标账号；不一定是消息正文中的接收人，也可以是发送人。
    std::int64_t recipient_id;
    protocol::Frame notification;
};

// 业务返回响应、可选身份变更与投递动作；外层任务负责切换到对应 strand。
struct DispatchResult {
    protocol::Frame response;
    std::optional<std::int64_t> authenticated_user_id;
    std::vector<PendingDelivery> deliveries;
};

// 共享业务入口只借用长期服务；不持有任何连接的身份或状态。
class MessageDispatcher final {
public:
    // LogicContext 保证本组存储活到逻辑任务结束；构造时只保存引用。
    MessageDispatcher(auth::TokenStore& tokens, storage::MessageStore& messages,
                      storage::FriendStore& friends, storage::UserDirectory& users);

    // 仅由所属 LogicContext 的 strand 串行调用；不保存请求引用或访问 Session。
    DispatchResult dispatch(const protocol::Frame& request,
                            std::optional<std::int64_t> user_id);

private:
    auth::TokenStore& tokens_;
    storage::MessageStore& messages_;
    storage::FriendStore& friends_;
    storage::UserDirectory& users_;
};

} // namespace uuchat::chat::business
