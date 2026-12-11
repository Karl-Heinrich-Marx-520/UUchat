#include "LogicContext.h"

#include <boost/mysql/is_fatal_error.hpp>
#include <boost/system/system_error.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <cassert>

namespace uuchat::chat {

namespace {
// 明确列出依赖 MySQL 的协议；认证和回显不因数据库恢复而等待或失败。
std::optional<business::ErrorCode> storage_error_for(protocol::MessageId id) {
    using namespace business;
    switch (id) {
    case kSendMessageRequest:
    case kReadMessagesRequest:
    case kReadHistoryRequest:
    case kReadConversationsRequest:
        return ErrorCode::message_storage_unavailable;
    case kSubmitFriendRequest:
    case kDecideFriendRequest:
    case kReadFriendRequests:
    case kReadFriendsRequest:
        return ErrorCode::friend_storage_unavailable;
    case kSearchUserRequest:
        return ErrorCode::user_directory_unavailable;
    default:
        return std::nullopt;
    }
}
} // namespace

// 先建立本组执行器和连接，再构造借用连接的存储及借用存储的分发器。
LogicContext::LogicContext(boost::asio::thread_pool& logic_pool,
                           const uuchat::storage::MySqlConfig& mysql_config)
    : strand_(boost::asio::make_strand(logic_pool)),
      database_(mysql_config),
      messages_(database_),
      friends_(database_),
      users_(database_),
      dispatcher_(tokens_, messages_, friends_, users_) {}

// 不暴露裸线程池，Session 必须把业务任务投到这一组资源的 strand。
const LogicContext::Executor& LogicContext::executor() const noexcept {
    return strand_;
}

// strand 保护恢复、语句准备及整次业务；数据库异常只在此边界转换为原业务错误。
business::DispatchResult LogicContext::dispatch(const protocol::Frame& request,
                                               std::optional<std::int64_t> user_id) {
    assert(strand_.running_in_this_thread());
    const auto storage_error = storage_error_for(request.id);
    if (!user_id || !storage_error) {
        return dispatcher_.dispatch(request, user_id);
    }

    try {
        // 第 1 步：仅故障组的后续存储请求触发一次恢复；准备未完成则一直保持未就绪。
        if (!database_ready_) {
            database_.reconnect();
            messages_.prepare_statements();
            friends_.prepare_statements();
            users_.prepare_statements();
            database_ready_ = true;
            spdlog::info("ChatServer MySQL connection and Store statements restored.");
        }
        // 第 2 步：本次只执行一次业务；异常前提交结果可能未知，不能自动重放写入。
        return dispatcher_.dispatch(request, user_id);
    } catch (const boost::system::system_error& error) {
        // 第 3 步：普通 SQL 错误不破坏连接；网络/协议致命错误留待后续请求恢复。
        if (boost::mysql::is_fatal_error(error.code())) {
            database_ready_ = false;
        }
        spdlog::warn("ChatServer storage request failed; request_id={}; recovery_pending={}; reason={}",
                     request.id, !database_ready_, error.code().message());
        const auto message = *storage_error == business::ErrorCode::user_directory_unavailable
            ? "user directory unavailable"
            : *storage_error == business::ErrorCode::friend_storage_unavailable
                ? "friend storage unavailable" : "message storage unavailable";
        return {{business::kErrorResponse, nlohmann::json{
            {"error", static_cast<int>(*storage_error)}, {"msg", message},
            {"request_id", request.id},
        }.dump()}, std::nullopt, {}};
    }
}

} // namespace uuchat::chat
