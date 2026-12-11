#pragma once

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

#include <memory>
#include <string>

namespace uuchat::gate {

class LogicSystem;

// 管理一个 HTTP 客户端连接：读取请求、交给业务处理、写回响应并关闭连接。
class HttpConnection final : public std::enable_shared_from_this<HttpConnection> {
public:
    using Request = boost::beast::http::request<boost::beast::http::string_body>;

    // 接管 acceptor 创建的 socket，并保存逻辑系统引用。
    HttpConnection(boost::asio::ip::tcp::socket socket, LogicSystem& logic_system);

    // 启动本连接的超时计时器和第一次异步读取。
    void start();

    // 取得已经读完的 HTTP 请求，供 LogicSystem 读取请求体。
    const Request& request() const noexcept;

    // 写入统一格式的 JSON 响应。
    void set_json_response(boost::beast::http::status status,
                           const nlohmann::json& payload);

    // 写入简单文本响应，主要用于未知路由和学习调试。
    void set_text_response(boost::beast::http::status status,
                           std::string body);

private:
    using Response = boost::beast::http::response<boost::beast::http::string_body>;

    // 异步读取一条 HTTP 请求。
    void read_request();

    // 按请求方法选择 GET 或 POST 路由。
    void handle_request();

    // 异步写出 response_，完成后关闭本连接。
    void write_response();

    // 启动当前请求的超时计时器。
    void start_deadline();

    // 超时、读写失败或响应完成后关闭 socket。
    void close();

    boost::asio::ip::tcp::socket socket_;
    boost::beast::flat_buffer buffer_;
    boost::asio::steady_timer deadline_;
    Request request_;
    Response response_;
    LogicSystem& logic_system_;
};

} // namespace uuchat::gate
