#pragma once

#include "FriendStore.h"
#include "MessageDispatcher.h"
#include "MessageStore.h"
#include "TokenStore.h"
#include "UserDirectory.h"

#include <boost/asio/strand.hpp>
#include <boost/asio/thread_pool.hpp>

#include <cstdint>
#include <optional>

namespace uuchat::chat {

// 一组串行执行业务的资源；借用逻辑池，拥有连接、存储和分发器，不创建线程。
class LogicContext final {
public:
    using Executor = boost::asio::strand<boost::asio::thread_pool::executor_type>;

    // 启动时连接 MySQL 并准备语句；调用方保证线程池和本对象活到业务任务收尾。
    LogicContext(boost::asio::thread_pool& logic_pool,
                 const uuchat::storage::MySqlConfig& mysql_config);

    // 资源不可复制，避免分发器和存储的引用仍指向另一个对象的成员。
    LogicContext(const LogicContext&) = delete;
    LogicContext& operator=(const LogicContext&) = delete;

    // 返回本组资源的串行入口；只能在本对象存活期间使用。
    const Executor& executor() const noexcept;

    // strand 内处理业务与数据库故障；后续存储请求恢复连接和语句，不重放失败请求。
    business::DispatchResult dispatch(const protocol::Frame& request,
                                      std::optional<std::int64_t> user_id);

private:
    Executor strand_;
    auth::TokenStore tokens_;
    // 按声明顺序构造，先连接再准备语句；逆序析构时先销毁分发器和存储。
    uuchat::storage::MySqlConnection database_;
    storage::MessageStore messages_;
    storage::FriendStore friends_;
    storage::UserDirectory users_;
    business::MessageDispatcher dispatcher_;
    // 连接与全部 Store 语句准备完成才为 true；只在本组 strand 内访问。
    bool database_ready_ = true;
};

} // namespace uuchat::chat
