#include "MessageDispatcher.h"
#include "FriendStore.h"
#include "MessageStore.h"
#include "TokenStore.h"
#include "UserDirectory.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <charconv>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uuchat::chat::business {

namespace {

constexpr std::size_t kMaxFriendGreetingBytes = 256;

// 固定长度的错误说明生成小响应；request_id 指明被拒绝的请求类型。
protocol::Frame error_response(protocol::MessageId request_id, ErrorCode error,
                               std::string_view message) {
    return {kErrorResponse, nlohmann::json{
        {"error", static_cast<int>(error)},
        {"msg", message},
        {"request_id", request_id},
    }.dump()};
}

// 收件与历史使用相同的记录字段；保存检查与实际读取复用同一表示。
nlohmann::json message_json(const storage::StoredMessage& message) {
    return {
        {"message_id", message.id}, {"sender_id", message.sender_id},
        {"text", message.text}, {"created_at", message.created_at},
    };
}

// 会话提供对方公开资料和完整的最后消息，字段与已有消息模型一致。
nlohmann::json conversation_json(const storage::StoredConversation& conversation) {
    return {
        {"peer_id", conversation.peer_id}, {"username", conversation.username},
        {"last_message", message_json(conversation.last_message)},
    };
}

// 会话按最后消息 ID 降序翻页；空页保留请求游标，不假造下一页进度。
std::string serialize_conversation_page(const nlohmann::json& conversations,
                                         std::int64_t next_before_message_id, bool has_more) {
    return nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"conversations", conversations},
        {"next_before_message_id", next_before_message_id}, {"has_more", has_more},
    }.dump();
}

// 按实际 JSON 编码计算帧体长度；空页保留请求游标，非空页使用最后返回的消息 ID。
std::string serialize_message_page(const nlohmann::json& messages,
                                   std::int64_t next_message_id, bool has_more) {
    return nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"messages", messages},
        {"next_message_id", next_message_id}, {"has_more", has_more},
    }.dump();
}

// 历史降序返回，游标指向本页最早记录；外层 peer_id 区分正在查询的私聊。
std::string serialize_history_page(const nlohmann::json& messages, std::int64_t peer_id,
                                   std::int64_t next_before_message_id, bool has_more) {
    return nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"peer_id", peer_id}, {"messages", messages},
        {"next_before_message_id", next_before_message_id}, {"has_more", has_more},
    }.dump();
}

// 为当前查看人序列化申请，username 始终表示对方；两端身份用于判断方向和权限。
nlohmann::json friend_request_json(const storage::StoredFriendRequest& application,
                                   std::int64_t viewer_id) {
    return {
        {"application_id", application.id}, {"requester_id", application.requester_id},
        {"recipient_id", application.recipient_id},
        {"username", viewer_id == application.requester_id
            ? application.recipient_username : application.username},
        {"greeting", application.greeting},
        {"status", application.status}, {"created_at", application.created_at},
    };
}

// 空页保留原游标；非空页的下一游标只能指向实际装入的最后一条申请。
std::string serialize_friend_page(const nlohmann::json& applications,
                                  std::int64_t next_application_id, bool has_more) {
    return nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"applications", applications},
        {"next_application_id", next_application_id}, {"has_more", has_more},
    }.dump();
}

// 好友列表使用对方用户 ID 游标，与申请 ID 和消息 ID 的查询进度分开。
std::string serialize_friends_page(const nlohmann::json& friends,
                                   std::int64_t next_peer_id, bool has_more) {
    return nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"friends", friends},
        {"next_peer_id", next_peer_id}, {"has_more", has_more},
    }.dump();
}

// 在逻辑线程校验凭据，只把成功的用户 ID 作为结果返回给 Session strand。
DispatchResult handle_authenticate(const protocol::Frame& request, const nlohmann::json& input,
                                   auth::TokenStore& tokens) {
    // 第 1 步：检查认证字段，用户 ID 与 user.proto 的 int64 契约一致。
    if (!input.is_object() || !input.contains("user_id")
        || !input["user_id"].is_number_integer() || input["user_id"] <= 0
        || input["user_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("token") || !input["token"].is_string()
        || input["token"].get_ref<const std::string&>().empty()) {
        return {error_response(request.id, ErrorCode::invalid_payload,
                               "positive int64 user_id and nonempty string token required"),
                std::nullopt};
    }

    // 第 2 步：必须匹配用户 ID 与 Token 这一对凭据；失败不产生身份变更。
    const auto user_id = input["user_id"].get<std::int64_t>();
    const auto& token = input["token"].get_ref<const std::string&>();
    try {
        if (!tokens.verify(user_id, token)) {
            return {error_response(request.id, ErrorCode::invalid_token, "invalid user id or token"),
                    std::nullopt};
        }
    } catch (const sw::redis::Error&) {
        // 存储不可用与凭据不匹配分开返回；逻辑线程继续服务其他请求。
        return {error_response(request.id, ErrorCode::authentication_unavailable,
                               "authentication storage unavailable"),
                std::nullopt};
    }
    return {{kAuthenticateResponse, nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"user_id", user_id},
    }.dump()}, user_id};
}

// 校验 JSON 回显请求并构造响应；业务失败作为回包返回，不关闭连接。
protocol::Frame handle_echo(const protocol::Frame& request, const nlohmann::json& input) {
    // 第 1 步：先检查对象与字符串类型，再读取字段；额外字段不参与回显。
    if (!input.is_object() || !input.contains("text") || !input["text"].is_string()) {
        return error_response(request.id, ErrorCode::invalid_payload,
                              "text must be a string in a json object");
    }

    // 第 2 步：响应自带结果字段，不能假定其长度一定不超过输入帧。
    auto body = nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"text", input["text"]},
    }.dump();
    if (body.size() > protocol::kMaxBodyLength) {
        return error_response(request.id, ErrorCode::response_too_large,
                              "response body too large");
    }
    return {kEchoResponse, std::move(body)};
}

// 发送方取认证身份；只有数据库保存成功才返回在线投递动作。
DispatchResult handle_send_message(const protocol::Frame& request, const nlohmann::json& input,
                                   std::int64_t sender_id, storage::MessageStore& messages) {
    // 第 1 步：验证正整数接收方 ID 与非空文本。
    if (!input.is_object() || !input.contains("recipient_id")
        || !input["recipient_id"].is_number_integer() || input["recipient_id"] <= 0
        || input["recipient_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("request_id") || !input["request_id"].is_string()
        || input["request_id"].get_ref<const std::string&>().size() != 36
        || !input.contains("text") || !input["text"].is_string()
        || input["text"].get_ref<const std::string&>().empty()) {
        return {error_response(request.id, ErrorCode::invalid_payload,
                               "positive int64 recipient_id, nonempty text and request_id required"),
                std::nullopt};
    }

    // 第 2 步：预估完整推送与三种单条页，保证消息保存后能够同步和取回。
    const auto recipient_id = input["recipient_id"].get<std::int64_t>();
    const auto& text = input["text"].get_ref<const std::string&>();
    const auto largest_id = std::numeric_limits<std::int64_t>::max();
    const storage::StoredMessage preview{
        largest_id, sender_id, text, "0000-00-00 00:00:00.000000",
    };
    // 注册用户名最多 32 个 ASCII 字母/数字/下划线，保存检查预留这个最大公开资料长度。
    const storage::StoredConversation conversation_preview{largest_id, std::string(32, 'x'), preview};
    if (nlohmann::json{{"message_id", largest_id}, {"sender_id", sender_id},
                        {"recipient_id", recipient_id}, {"text", text}}.dump().size()
            > protocol::kMaxBodyLength
        || serialize_message_page(nlohmann::json::array({message_json(preview)}),
                               largest_id, false).size() > protocol::kMaxBodyLength
        || serialize_history_page(nlohmann::json::array({message_json(preview)}),
                                   largest_id, largest_id, false).size() > protocol::kMaxBodyLength
        || serialize_conversation_page(
            nlohmann::json::array({conversation_json(conversation_preview)}),
            largest_id, false).size() > protocol::kMaxBodyLength) {
        return {error_response(request.id, ErrorCode::response_too_large,
                               "message too large for read response"), std::nullopt};
    }

    // 第 3 步：同步写入所属 LogicContext 拥有的存储；数据库故障不能伪装成已保存。
    const auto& request_id = input["request_id"].get_ref<const std::string&>();
    if (!std::all_of(request_id.begin(), request_id.end(), [](unsigned char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || ch == '-';
        })) {
        return {error_response(request.id, ErrorCode::invalid_payload, "invalid request_id"), std::nullopt};
    }
    const auto saved = messages.save_message(sender_id, recipient_id, text, request_id);
    if (!saved) {
        return {error_response(request.id, ErrorCode::recipient_not_found,
                               "recipient not found"), std::nullopt};
    }
    if (saved->conflict) {
        return {error_response(request.id, ErrorCode::message_request_conflict,
                               "request_id already used for different message"), std::nullopt};
    }

    // 第 4 步：当前请求单独确认；完整消息同步给双方全部连接，按消息 ID 合并。
    protocol::Frame response{kSendMessageResponse, nlohmann::json{
        {"error", 0}, {"msg", "saved"}, {"message_id", saved->id},
    }.dump()};
    if (!saved->created) return {std::move(response), std::nullopt, {}};
    protocol::Frame notification{kMessageNotification, nlohmann::json{
        {"message_id", saved->id}, {"sender_id", sender_id},
        {"recipient_id", recipient_id}, {"text", text},
    }.dump()};
    DispatchResult result{std::move(response), std::nullopt,
                          {PendingDelivery{recipient_id, notification}}};
    // 给自己发消息时两个参与者相同，只广播一次。
    if (sender_id != recipient_id) {
        result.deliveries.push_back(PendingDelivery{sender_id, std::move(notification)});
    }
    return result;
}

// 接收方只能来自 Session 身份；读取不删除消息，也不标记已送达。
protocol::Frame handle_read_messages(const protocol::Frame& request, const nlohmann::json& input,
                                     std::int64_t recipient_id, storage::MessageStore& messages) {
    // 第 1 步：游标是非负 int64，每次请求读取 1 至 20 条；额外身份字段不参与查询。
    if (!input.is_object() || !input.contains("after_message_id")
        || !input["after_message_id"].is_number_integer() || input["after_message_id"] < 0
        || input["after_message_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("limit") || !input["limit"].is_number_integer()
        || input["limit"] < 1 || input["limit"] > 20) {
        return error_response(request.id, ErrorCode::invalid_payload,
                              "nonnegative int64 after_message_id and limit from 1 to 20 required");
    }
    const auto after_message_id = input["after_message_id"].get<std::int64_t>();
    const auto limit = input["limit"].get<std::size_t>();

    // 第 2 步：多读一条判断是否还有后续消息；数据库失败不能冒充空收件箱。
    const auto rows = messages.read_messages(recipient_id, after_message_id, limit + 1);

    // 第 3 步：逐条试装页面，同时满足条数和帧体上限；游标只覆盖真正返回的记录。
    auto page = nlohmann::json::array();
    auto body = serialize_message_page(page, after_message_id, false);
    for (const auto& row : rows) {
        if (page.size() == limit) {
            break;
        }
        page.push_back(message_json(row));
        auto candidate = serialize_message_page(page, row.id, page.size() < rows.size());
        if (candidate.size() > protocol::kMaxBodyLength) {
            if (page.size() == 1) {
                // 兼容旧版本或外部写入的超长记录；明确报错，不跳过它推进游标。
                return error_response(request.id, ErrorCode::response_too_large,
                                      "stored message too large for read response");
            }
            // body 仍是上一条装入后的完整页，且因存在当前记录而已带 has_more=true。
            break;
        }
        body = std::move(candidate);
    }
    return {kReadMessagesResponse, std::move(body)};
}

// 身份只来自 Session；客户端只能选择对方和向更早记录翻页的游标。
protocol::Frame handle_read_history(const protocol::Frame& request, const nlohmann::json& input,
                                    std::int64_t self_id, storage::MessageStore& messages) {
    // 第 1 步：在协议边界验证正整数 peer_id、非负 before_message_id 和 1 至 20 的 limit。
    if (!input.is_object() || !input.contains("peer_id")
        || !input["peer_id"].is_number_integer() || input["peer_id"] <= 0
        || input["peer_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("before_message_id") || !input["before_message_id"].is_number_integer()
        || input["before_message_id"] < 0
        || input["before_message_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("limit") || !input["limit"].is_number_integer()
        || input["limit"] < 1 || input["limit"] > 20) {
        return error_response(request.id, ErrorCode::invalid_payload,
                              "positive int64 peer_id, nonnegative int64 before_message_id "
                              "and limit from 1 to 20 required");
    }
    const auto peer_id = input["peer_id"].get<std::int64_t>();
    const auto before_message_id = input["before_message_id"].get<std::int64_t>();
    const auto limit = input["limit"].get<std::size_t>();

    // 第 2 步：降序多取一条判断是否还有更早消息；不存在的对方或没有聊天记录均为空页。
    const auto rows = messages.read_history(self_id, peer_id, before_message_id, limit + 1);

    // 第 3 步：逐条试装，游标只覆盖实际返回的记录；字节不足时留下当前记录给下一页。
    auto page = nlohmann::json::array();
    auto body = serialize_history_page(page, peer_id, before_message_id, false);
    for (const auto& row : rows) {
        if (page.size() == limit) {
            break;
        }
        page.push_back(message_json(row));
        auto candidate = serialize_history_page(page, peer_id, row.id, page.size() < rows.size());
        if (candidate.size() > protocol::kMaxBodyLength) {
            if (page.size() == 1) {
                // 旧版或外部写入记录可能超过新响应上限，明确报错，不越过记录推进游标。
                return error_response(request.id, ErrorCode::response_too_large,
                                      "stored message too large for history response");
            }
            break;
        }
        body = std::move(candidate);
    }
    return {kReadHistoryResponse, std::move(body)};
}

// 申请人只取 Session 身份；新记录落库后返回在线通知动作，不直接访问连接。
DispatchResult handle_submit_friend(const protocol::Frame& request, const nlohmann::json& input,
                                    std::int64_t requester_id, storage::FriendStore& friends) {
    // 第 1 步：验证对方 ID 与限长验证消息；允许空验证消息，不接受给自己的申请。
    if (!input.is_object() || !input.contains("peer_id")
        || !input["peer_id"].is_number_integer() || input["peer_id"] <= 0
        || input["peer_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("greeting") || !input["greeting"].is_string()
        || input["greeting"].get_ref<const std::string&>().size() > kMaxFriendGreetingBytes) {
        return {error_response(request.id, ErrorCode::invalid_payload,
                              "positive int64 peer_id and string greeting up to 256 UTF-8 bytes required"),
                std::nullopt};
    }
    const auto peer_id = input["peer_id"].get<std::int64_t>();
    if (peer_id == requester_id) {
        return {error_response(request.id, ErrorCode::invalid_payload, "cannot add yourself"),
                std::nullopt};
    }

    // 第 2 步：预留最大 ID、32 字符用户名最坏转义与状态、时间，保证新申请可单条读取。
    const auto& greeting = input["greeting"].get_ref<const std::string&>();
    const auto largest_id = std::numeric_limits<std::int64_t>::max();
    const storage::StoredFriendRequest preview{
        largest_id, requester_id, std::string(32, '\x01'), greeting,
        "accepted", "0000-00-00 00:00:00.000000",
        largest_id, std::string(32, '\x01'),
    };
    if (serialize_friend_page(nlohmann::json::array({friend_request_json(preview, requester_id)}),
                              largest_id, false).size() > protocol::kMaxBodyLength) {
        return {error_response(request.id, ErrorCode::response_too_large,
                              "greeting too large for friend request read response"), std::nullopt};
    }

    // 第 3 步：存储事务协调并发的保存或复用申请；SQL 异常交给外层 LogicContext 转换。
    const auto application = friends.submit_request(requester_id, peer_id, greeting);
    if (!application) {
        return {error_response(request.id, ErrorCode::recipient_not_found, "recipient not found"),
                std::nullopt};
    }

    // 第 4 步：仅首次创建向双方同步完整申请；username 按各自查看方向序列化。
    const auto& saved = application->application;
    DispatchResult result{{kSubmitFriendResponse, nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"application_id", saved.id},
        {"peer_id", peer_id}, {"status", saved.status},
    }.dump()}, std::nullopt};
    if (application->created) {
        for (const auto user_id : {requester_id, peer_id}) {
            result.deliveries.push_back(PendingDelivery{
                user_id, {kFriendRequestNotification, friend_request_json(saved, user_id).dump()}});
        }
    }
    return result;
}

// 决定来自动作字段，权限来自 Session；同意与关系写入由存储事务共同完成。
DispatchResult handle_decide_friend(const protocol::Frame& request, const nlohmann::json& input,
                                    std::int64_t recipient_id, storage::FriendStore& friends) {
    // 第 1 步：只允许正整数申请 ID 和 accept/reject，不使用客户端附带的用户身份。
    if (!input.is_object() || !input.contains("application_id")
        || !input["application_id"].is_number_integer() || input["application_id"] <= 0
        || input["application_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("action") || !input["action"].is_string()
        || (input["action"] != "accept" && input["action"] != "reject")) {
        return {error_response(request.id, ErrorCode::invalid_payload,
                              "positive int64 application_id and accept/reject action required"), std::nullopt};
    }

    // 第 2 步：不存在与不属于本人使用同一错误，失败不产生成功确认或通知。
    const bool accept = input["action"] == "accept";
    const auto decision = friends.decide_request(recipient_id, input["application_id"].get<std::int64_t>(), accept);
    if (!decision) {
        return {error_response(request.id, ErrorCode::friend_request_not_found,
                              "received friend request not found"), std::nullopt};
    }
    const auto& application = decision->application;
    if (application.status != (accept ? "accepted" : "rejected")) {
        return {error_response(request.id, ErrorCode::friend_request_conflict,
                              "friend request already decided differently"), std::nullopt};
    }

    // 第 3 步：当前请求有自己的确认；首次提交终态才通知双方全部在线连接。
    DispatchResult result{{kDecideFriendResponse, nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"application", friend_request_json(application, recipient_id)},
    }.dump()}, std::nullopt};
    if (decision->changed) {
        for (const auto user_id : {application.requester_id, recipient_id}) {
            result.deliveries.push_back(PendingDelivery{
                user_id, {kFriendDecisionNotification, friend_request_json(application, user_id).dump()}});
        }
    }
    return result;
}

// 查询身份只取 Session；返回本人参与的申请，读取不会改变处理状态。
protocol::Frame handle_read_friend_requests(const protocol::Frame& request, const nlohmann::json& input,
                                            std::int64_t user_id,
                                            storage::FriendStore& friends) {
    // 第 1 步：输入边界只接收非负 int64 游标与 1 至 20 的条数；额外身份字段不生效。
    if (!input.is_object() || !input.contains("after_application_id")
        || !input["after_application_id"].is_number_integer() || input["after_application_id"] < 0
        || input["after_application_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("limit") || !input["limit"].is_number_integer()
        || input["limit"] < 1 || input["limit"] > 20) {
        return error_response(request.id, ErrorCode::invalid_payload,
                              "nonnegative int64 after_application_id and limit from 1 to 20 required");
    }
    const auto after_application_id = input["after_application_id"].get<std::int64_t>();
    const auto limit = input["limit"].get<std::size_t>();

    // 第 2 步：多查一条判断后续；数据库错误不能返回成正常空页。
    const auto rows = friends.read_requests(user_id, after_application_id, limit + 1);

    // 第 3 步：逐条试装，同时限制条数和字节；被截下的申请仍留给下一页。
    auto page = nlohmann::json::array();
    auto body = serialize_friend_page(page, after_application_id, false);
    for (const auto& row : rows) {
        if (page.size() == limit) {
            break;
        }
        page.push_back(friend_request_json(row, user_id));
        auto candidate = serialize_friend_page(page, row.id, page.size() < rows.size());
        if (candidate.size() > protocol::kMaxBodyLength) {
            if (page.size() == 1) {
                return error_response(request.id, ErrorCode::response_too_large,
                                      "stored application too large for read response");
            }
            break;
        }
        body = std::move(candidate);
    }
    return {kReadFriendResponse, std::move(body)};
}

// 查询本人已有关系；申请终态仅用于通知，不能替代好友关系表。
protocol::Frame handle_read_friends(const protocol::Frame& request, const nlohmann::json& input,
                                    std::int64_t user_id, storage::FriendStore& friends) {
    // 第 1 步：只接受分页条件，客户端附带的身份字段不参与查询。
    if (!input.is_object() || !input.contains("after_peer_id")
        || !input["after_peer_id"].is_number_integer() || input["after_peer_id"] < 0
        || input["after_peer_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("limit") || !input["limit"].is_number_integer()
        || input["limit"] < 1 || input["limit"] > 20) {
        return error_response(request.id, ErrorCode::invalid_payload,
                              "nonnegative int64 after_peer_id and limit from 1 to 20 required");
    }
    const auto after_peer_id = input["after_peer_id"].get<std::int64_t>();
    const auto limit = input["limit"].get<std::size_t>();

    // 第 2 步：多取一条判断后续，数据库失败不能伪装成没有好友。
    const auto rows = friends.read_friends(user_id, after_peer_id, limit + 1);

    // 第 3 步：按条数和编码后字节数截页，只推进到真正放入本页的对方 ID。
    auto page = nlohmann::json::array();
    auto body = serialize_friends_page(page, after_peer_id, false);
    for (const auto& row : rows) {
        if (page.size() == limit) break;
        page.push_back(nlohmann::json{
            {"peer_id", row.peer_id}, {"username", row.username}, {"created_at", row.created_at},
        });
        auto candidate = serialize_friends_page(page, row.peer_id, page.size() < rows.size());
        if (candidate.size() > protocol::kMaxBodyLength) {
            if (page.size() == 1) {
                return error_response(request.id, ErrorCode::response_too_large,
                                      "stored friend too large for read response");
            }
            break;
        }
        body = std::move(candidate);
    }
    return {kReadFriendsResponse, std::move(body)};
}

// 汇总已认证用户的双方消息；只返回会话资料，不修改消息、关系或已读状态。
protocol::Frame handle_read_conversations(const protocol::Frame& request, const nlohmann::json& input,
                                          std::int64_t self_id, storage::MessageStore& messages) {
    // 第 1 步：只接受非负游标和 1 至 20 条上限，客户端附带身份不会参与查询。
    if (!input.is_object() || !input.contains("before_message_id")
        || !input["before_message_id"].is_number_integer() || input["before_message_id"] < 0
        || input["before_message_id"] > std::numeric_limits<std::int64_t>::max()
        || !input.contains("limit") || !input["limit"].is_number_integer()
        || input["limit"] < 1 || input["limit"] > 20) {
        return error_response(request.id, ErrorCode::invalid_payload,
                              "nonnegative int64 before_message_id and limit from 1 to 20 required");
    }
    const auto before_message_id = input["before_message_id"].get<std::int64_t>();
    const auto limit = input["limit"].get<std::size_t>();

    // 第 2 步：多取一项判断后续，消息存储故障与没有会话分别响应。
    const auto rows = messages.read_conversations(self_id, before_message_id, limit + 1);

    // 第 3 步：按条数和实际编码字节截页，游标只推进到真正装入的最后消息 ID。
    auto page = nlohmann::json::array();
    auto body = serialize_conversation_page(page, before_message_id, false);
    for (const auto& row : rows) {
        if (page.size() == limit) break;
        page.push_back(conversation_json(row));
        auto candidate = serialize_conversation_page(
            page, row.last_message.id, page.size() < rows.size());
        if (candidate.size() > protocol::kMaxBodyLength) {
            if (page.size() == 1) {
                return error_response(request.id, ErrorCode::response_too_large,
                                      "stored conversation too large for read response");
            }
            break;
        }
        body = std::move(candidate);
    }
    return {kReadConversationsResponse, std::move(body)};
}

// 只做精确查询；不存在是成功的空结果，数据库故障是可重试的业务错误。
protocol::Frame handle_search_user(const protocol::Frame& request, const nlohmann::json& input,
                                   storage::UserDirectory& users) {
    // 第 1 步：要求明确查询类型，避免纯数字用户名与用户 ID 混淆。
    if (!input.is_object() || !input.contains("type") || !input["type"].is_string()
        || !input.contains("query") || !input["query"].is_string()) {
        return error_response(request.id, ErrorCode::invalid_payload,
                              "string type and query required");
    }
    const auto& type = input["type"].get_ref<const std::string&>();
    const auto& query = input["query"].get_ref<const std::string&>();
    std::int64_t id = 0;
    if (type == "id") {
        const auto [end, error] = std::from_chars(query.data(), query.data() + query.size(), id);
        if (error != std::errc{} || end != query.data() + query.size() || id <= 0) {
            return error_response(request.id, ErrorCode::invalid_payload,
                                  "query must be a positive decimal int64 user id");
        }
    } else if (type != "username" || query.empty() || query.size() > 32) {
        return error_response(request.id, ErrorCode::invalid_payload,
                              "type must be id or username; username requires 1 to 32 bytes");
    }

    // 第 2 步：所属 Context 串行使用本组连接；此查询不依赖对方是否在线。
    const auto user = type == "id" ? users.find_by_id(id) : users.find_by_username(query);

    // 第 3 步：响应只暴露公开身份，不产生关系、在线投递或 Session 身份变更。
    nlohmann::json result = nullptr;
    if (user) result = {{"user_id", user->user_id}, {"username", user->username}};
    return {kSearchUserResponse, nlohmann::json{
        {"error", 0}, {"msg", "ok"}, {"found", user.has_value()}, {"user", std::move(result)},
    }.dump()};
}

} // namespace

// 借用所属 LogicContext 已构造的存储；不创建额外的 Redis 客户端或 MySQL 连接。
MessageDispatcher::MessageDispatcher(auth::TokenStore& tokens, storage::MessageStore& messages,
                                     storage::FriendStore& friends, storage::UserDirectory& users)
    : tokens_(tokens), messages_(messages), friends_(friends), users_(users) {}

// 认证请求可先于身份绑定到达；其他请求先检查身份，再按 ID 分发。
DispatchResult MessageDispatcher::dispatch(const protocol::Frame& request,
                                          std::optional<std::int64_t> user_id) {
    // 第 1 步：认证与身份错误优先于 JSON 解析。
    if (request.id == kAuthenticateRequest) {
        if (user_id) {
            return {error_response(request.id, ErrorCode::already_authenticated,
                                   "session already authenticated"), std::nullopt};
        }
    } else if (!user_id) {
        return {error_response(request.id, ErrorCode::authentication_required,
                               "authentication required"), std::nullopt};
    }

    // 第 2 步：先识别已支持的消息，保持未知消息优先于 JSON 错误。
    switch (request.id) {
    case kAuthenticateRequest:
    case kEchoRequest:
    case kSendMessageRequest:
    case kReadMessagesRequest:
    case kReadHistoryRequest:
    case kSubmitFriendRequest:
    case kReadFriendRequests:
    case kDecideFriendRequest:
    case kReadFriendsRequest:
    case kSearchUserRequest:
    case kReadConversationsRequest:
        break;
    default:
        return {error_response(request.id, ErrorCode::unknown_message, "unknown message id"),
                std::nullopt};
    }

    // 第 3 步：只解析一次；处理函数借用本次调用期间的 JSON。
    const auto input = nlohmann::json::parse(request.body, nullptr, false);
    if (input.is_discarded()) {
        return {error_response(request.id, ErrorCode::invalid_json, "invalid json"), std::nullopt};
    }

    // 第 4 步：各处理函数只检查自身字段并执行业务。
    switch (request.id) {
    case kAuthenticateRequest:
        return handle_authenticate(request, input, tokens_);
    case kEchoRequest:
        return {handle_echo(request, input), std::nullopt};
    case kSendMessageRequest:
        return handle_send_message(request, input, *user_id, messages_);
    case kReadMessagesRequest:
        return {handle_read_messages(request, input, *user_id, messages_), std::nullopt};
    case kReadHistoryRequest:
        return {handle_read_history(request, input, *user_id, messages_), std::nullopt};
    case kSubmitFriendRequest:
        return handle_submit_friend(request, input, *user_id, friends_);
    case kReadFriendRequests:
        return {handle_read_friend_requests(request, input, *user_id, friends_), std::nullopt};
    case kDecideFriendRequest:
        return handle_decide_friend(request, input, *user_id, friends_);
    case kReadFriendsRequest:
        return {handle_read_friends(request, input, *user_id, friends_), std::nullopt};
    case kSearchUserRequest:
        return {handle_search_user(request, input, users_), std::nullopt};
    case kReadConversationsRequest:
        return {handle_read_conversations(request, input, *user_id, messages_), std::nullopt};
    default:
        return {error_response(request.id, ErrorCode::unknown_message, "unknown message id"),
                std::nullopt};
    }
}

} // namespace uuchat::chat::business
