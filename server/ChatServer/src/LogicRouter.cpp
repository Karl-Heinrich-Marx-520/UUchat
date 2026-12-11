#include "LogicRouter.h"

#include <algorithm>

namespace uuchat::chat {

// 每次构造一个完整 Context，Store 与 Dispatcher 始终引用该 Context 自己的资源。
LogicRouter::LogicRouter(std::size_t concurrency,
                         const uuchat::storage::MySqlConfig& mysql_config)
    : pool_(std::max<std::size_t>(1, concurrency)) {
    const auto count = std::max<std::size_t>(1, concurrency);
    contexts_.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        contexts_.push_back(std::make_unique<LogicContext>(pool_, mysql_config));
    }
}

// 不能只依赖 pool_ 的析构：它发生在 contexts_ 销毁之后，业务引用届时已失效。
LogicRouter::~LogicRouter() {
    pool_.join();
}

// 原子计数只分配轮询序号；连接操作的串行性由选中 Context 的 strand 提供。
LogicContext& LogicRouter::next() noexcept {
    const auto index = next_.fetch_add(1, std::memory_order_relaxed) % contexts_.size();
    return *contexts_[index];
}

// 资源组启动后不增删，因此可在 I/O worker 中直接读取数量。
std::size_t LogicRouter::size() const noexcept {
    return contexts_.size();
}

} // namespace uuchat::chat
