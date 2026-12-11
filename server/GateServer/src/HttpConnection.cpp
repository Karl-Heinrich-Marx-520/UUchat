#include "HttpConnection.h"

#include "LogicSystem.h"
#include "const.h"

#include <iostream>

namespace uuchat::gate {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

// 接管 socket，并让超时计时器使用同一个 executor。
HttpConnection::HttpConnection(tcp::socket socket, LogicSystem& logic_system)
    : socket_(std::move(socket)),
      deadline_(socket_.get_executor()),
      logic_system_(logic_system) {}

// 启动一次请求的超时监控和异步读取。
void HttpConnection::start() {
    start_deadline();
    read_request();
}

// 返回已经由 Beast 解析完成的请求，供业务层读取请求体。
const HttpConnection::Request& HttpConnection::request() const noexcept {
    return request_;
}

// 生成统一的 JSON 响应，并把 body 序列化为字符串。
void HttpConnection::set_json_response(http::status status,
                                       const nlohmann::json& payload) {
    response_ = {};
    response_.version(request_.version());
    response_.result(status);
    response_.keep_alive(false);
    response_.set(http::field::server, "UUchat-GateServer");
    response_.set(http::field::content_type, "application/json; charset=utf-8");
    response_.body() = payload.dump();
    response_.prepare_payload();
}

// 生成文本响应，便于返回未知路由等简单错误。
void HttpConnection::set_text_response(http::status status, std::string body) {
    response_ = {};
    response_.version(request_.version());
    response_.result(status);
    response_.keep_alive(false);
    response_.set(http::field::server, "UUchat-GateServer");
    response_.set(http::field::content_type, "text/plain; charset=utf-8");
    response_.body() = std::move(body);
    response_.prepare_payload();
}

// 异步读取一条 HTTP 请求，读取完成后交给路由层处理。
void HttpConnection::read_request() {
    // 第 1 步：Beast 异步读取完整请求，回调由当前 io_context 执行。
    http::async_read(
        socket_, buffer_, request_,
        [self = shared_from_this()](beast::error_code error, std::size_t) {
            // 第 2 步：客户端提前关闭时直接结束本连接。
            if (error == http::error::end_of_stream) {
                self->close();
                return;
            }
            // 第 3 步：其他读取错误只关闭连接，不再进入路由层。
            if (error) {
                std::cerr << "HTTP read failed: " << error.message() << '\n';
                self->close();
                return;
            }

            // 第 4 步：请求已完整读入 request_，取消读取超时并进入业务路由。
            self->deadline_.cancel();
            self->handle_request();
        });
}

// 根据请求方法选择路由；未知方法或路径直接生成错误响应。
void HttpConnection::handle_request() {
    // 第 1 步：按 HTTP 方法选择对应的路由表。
    if (request_.method() == http::verb::get) {
        if (!logic_system_.handle_get(request_.target(), *this)) {
            set_json_response(
                http::status::not_found,
                nlohmann::json{{"error", to_int(ErrorCode::route_not_found)},
                               {"msg", "route not found"}});
        }
    } else if (request_.method() == http::verb::post) {
        // 第 2 步：POST 请求先检查请求体大小，再交给业务处理。
        if (request_.body().size() > kMaxRequestBodyBytes) {
            set_json_response(
                http::status::payload_too_large,
                nlohmann::json{{"error", to_int(ErrorCode::invalid_json)},
                               {"msg", "request body is too large"}});
        } else if (!logic_system_.handle_post(request_.target(), *this)) {
            set_json_response(
                http::status::not_found,
                nlohmann::json{{"error", to_int(ErrorCode::route_not_found)},
                               {"msg", "route not found"}});
        }
    } else {
        // 第 3 步：当前阶段只支持 GET 和 POST，其他方法直接返回 405。
        set_json_response(
            http::status::method_not_allowed,
            nlohmann::json{{"error", to_int(ErrorCode::route_not_found)},
                           {"msg", "method not allowed"}});
    }

    // 第 4 步：路由已经填充 response_，统一异步写回并关闭连接。
    write_response();
}

// 异步写响应；当前阶段一个连接只处理一次请求，写完后关闭连接。
void HttpConnection::write_response() {
    auto self = shared_from_this();
    http::async_write(
        socket_, response_,
        [self](beast::error_code error, std::size_t) {
            if (error) {
                std::cerr << "HTTP write failed: " << error.message() << '\n';
            }
            self->close();
        });
}

// 为当前请求设置固定超时，避免连接一直占用服务器资源。
void HttpConnection::start_deadline() {
    deadline_.expires_after(std::chrono::seconds(30));
    deadline_.async_wait([self = shared_from_this()](beast::error_code error) {
        if (!error) {
            std::cerr << "HTTP request timed out\n";
            self->close();
        }
    });
}

// 取消计时器并关闭 socket；重复调用也是安全的。
void HttpConnection::close() {
    beast::error_code ignored;
    deadline_.cancel();
    socket_.shutdown(tcp::socket::shutdown_both, ignored);
    socket_.close(ignored);
}

} // namespace uuchat::gate
