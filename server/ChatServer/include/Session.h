#pragma once

#include "MessageProtocol.h"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/steady_timer.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <vector>

namespace uuchat::chat {

class Server;
class LogicRouter;

// 一条连接对应一个 Session；连接状态统一在自己的 strand 内访问，业务任务只处理独立消息。
class Session final : public std::enable_shared_from_this<Session> {
public:
    // 接管 socket 和连接 ID；server 与 Router 必须活到业务任务收尾。
    Session(boost::asio::ip::tcp::socket socket, Server& server,
            LogicRouter& logic_router, std::string id);

    // 最后一个网络回调或业务返回任务释放后记录析构。
    ~Session();

    // 返回构造时接收的只读连接 ID；引用仅在 Session 存活期间有效。
    const std::string& id() const noexcept;

    // 由 make_shared 创建并登记到 Server 后调用 1 次，启动读取与空闲超时等待。
    void start();

    // 将停止请求交给 strand；幂等关闭并提交一次注销，self 保活至回调结束。
    void stop();

    // Server 查到已认证连接后调用；接管帧并投到本 Session strand，停止后丢弃通知。
    void deliver(protocol::Frame notification);

private:
    // 只在 Session strand 使用；截止时重新检查最近活动，超时进入统一 stop。
    void wait_for_idle_timeout();

    // 已认证后在 I/O strand 校验心跳 JSON 并回应，不等待逻辑队列或数据库。
    void handle_heartbeat(const protocol::Frame& request);

    // 请求已出队且 processing_ 已置位；替换状态订阅、回传快照并推进下一条。
    void handle_query_online(const protocol::Frame& request);

    // 仅在 strand 内调用；prepare 取得解码器尾部，只保持一个读操作，self 保活。
    void read_next();

    // 由绑定 strand 的读回调调用；先 commit 再切帧，终止时调用 stop，否则继续读取。
    void handle_read(const boost::system::error_code& error, std::size_t bytes);

    // 仅在 strand 内调用；完整帧按到达顺序入队，空闲时提交第一个逻辑任务。
    void dispatch(protocol::Frame request);

    // 仅在 strand 内且无在途逻辑任务时调用；经 Router 选择 Context，结果应用后才提交下一条。
    void dispatch_next();

    // 仅在 strand 内调用；响应与推送统一编码排队，空闲时启动唯一的写操作。
    void send(protocol::MessageId id, std::string_view body);

    // 仅在 strand 内且无在途写时调用；帧移交写回调，完成后续发下一帧。
    void write_next();

    boost::asio::ip::tcp::socket socket_;
    boost::asio::strand<boost::asio::any_io_executor> strand_;
    boost::asio::steady_timer idle_timer_;
    // 单调时钟只用于本连接的活动间隔，不用于消息时间或跨机器比较。
    std::chrono::steady_clock::time_point last_activity_;
    Server& server_;
    LogicRouter& logic_router_;
    boost::asio::ip::tcp::endpoint peer_;
    const std::string id_;
    protocol::FrameDecoder decoder_;
    std::size_t received_bytes_ = 0;
    // 身份、请求队列和在途标志只在本 Session strand 内访问。
    std::optional<std::int64_t> user_id_;
    std::queue<protocol::Frame> request_queue_;
    bool processing_ = false;
    std::queue<std::vector<char>> send_queue_;
    bool writing_ = false;
    bool stopped_ = false;
};

} // namespace uuchat::chat
