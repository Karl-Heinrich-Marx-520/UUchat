#include "LogicSystem.h"

#include "HttpConnection.h"

#include <boost/system/system_error.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <iostream>
#include <optional>
#include <utility>

namespace uuchat::gate {

namespace {

// 生成统一的 JSON 错误响应，避免每个路由重复拼字段。
nlohmann::json error_payload(ErrorCode code, std::string_view message) {
    return nlohmann::json{{"error", to_int(code)}, {"msg", message}};
}

} // namespace

// 构造失败交给 main 结束程序；账号保存在 MySQL，凭据批次仍在每次启动时轮换。
LogicSystem::LogicSystem(std::string varify_server_address,
                         const storage::MySqlConfig& mysql_config,
                         std::string status_server_address)
    : varify_client_(std::move(varify_server_address)), users_(mysql_config),
      status_client_(std::move(status_server_address)) {
    // 保留现有重启后重新登录的策略；轮换 Token 批次不会删除数据库中的账号。
    tokens_.begin_account_epoch();
    register_handlers();
}

// 查找 GET 路由并执行处理函数。
bool LogicSystem::handle_get(std::string_view path, HttpConnection& connection) const {
    const auto iterator = get_handlers_.find(std::string(path));
    if (iterator == get_handlers_.end()) {
        return false;
    }

    iterator->second(connection);
    return true;
}

// 查找 POST 路由；SQL 的服务器与网络错误在 HTTP 边界统一转成 503。
bool LogicSystem::handle_post(std::string_view path, HttpConnection& connection) {
    const auto iterator = post_handlers_.find(std::string(path));
    if (iterator == post_handlers_.end()) {
        return false;
    }

    try {
        iterator->second(connection);
    } catch (const boost::system::system_error& error) {
        if (path == "/register" || path == "/login") {
            users_.note_storage_error(error.code());
        }
        // 不向客户端暴露 SQL 或字段；错误码只写到服务日志，方便区分网络与数据库失败。
        std::cerr << "Storage failed: " << error.code().message() << '\n';
        connection.set_json_response(
            boost::beast::http::status::service_unavailable,
            error_payload(ErrorCode::storage_unavailable, "account storage unavailable"));
    }
    return true;
}

// 把路由表和成员函数绑定起来，后续新增接口只需在这里登记。
void LogicSystem::register_handlers() {
    get_handlers_.emplace("/health", [this](HttpConnection& connection) {
        handle_health(connection);
    });
    post_handlers_.emplace("/register", [this](HttpConnection& connection) {
        handle_register(connection);
    });
    post_handlers_.emplace("/login", [this](HttpConnection& connection) {
        handle_login(connection);
    });

    post_handlers_.emplace("/get_varifycode", [this](HttpConnection& connection) {
        handle_get_verification_code(connection);
    });
    post_handlers_.emplace("/verify_varifycode", [this](HttpConnection& connection) {
        handle_verify_verification_code(connection);
    });
}

// 返回服务存活状态，供客户端和命令行检查服务器是否启动。
void LogicSystem::handle_health(HttpConnection& connection) const {
    connection.set_json_response(
        boost::beast::http::status::ok,
        nlohmann::json{{"error", to_int(ErrorCode::success)}, {"msg", "ok"}});
}

// 注册不依赖邮箱验证码；服务端校验是边界，不能依赖 Qt 已经检查过输入。
void LogicSystem::handle_register(HttpConnection& connection) {
    namespace http = boost::beast::http;

    // 第 1 步：只在 JSON 解析边界转换异常，再单独检查字段类型。
    nlohmann::json input;
    try {
        input = nlohmann::json::parse(connection.request().body());
    } catch (const nlohmann::json::exception&) {
        connection.set_json_response(
            http::status::bad_request, error_payload(ErrorCode::invalid_json, "invalid json"));
        return;
    }
    if (!input.is_object() || !input.contains("username") || !input["username"].is_string()
        || !input.contains("password") || !input["password"].is_string()
        || (input.contains("email") && !input["email"].is_string())) {
        connection.set_json_response(http::status::bad_request,
            error_payload(ErrorCode::invalid_registration,
                          "username and password must be strings; email is optional"));
        return;
    }

    // 第 2 步：账号按原样区分大小写；密码按 UTF-8 字节计长，不修剪或截断。
    const auto username = input["username"].get<std::string>();
    const auto& password = input["password"].get_ref<const std::string&>();
    const auto email = input.value("email", std::string{});
    if (!is_valid_username(username) || password.size() < 8 || password.size() > 128) {
        connection.set_json_response(http::status::bad_request,
            error_payload(ErrorCode::invalid_registration,
                          "username needs 3-32 ASCII letters, digits or underscore; password needs 8-128 UTF-8 bytes"));
        return;
    }
    if (!email.empty() && (email.size() > 254 || !is_valid_email(email))) {
        connection.set_json_response(
            http::status::bad_request, error_payload(ErrorCode::invalid_email, "invalid email"));
        return;
    }

    // 第 3 步：同步派生密码并插入 MySQL；唯一键冲突返回空值，成功则返回数据库 ID。
    const auto id = users_.register_user(username, password, email);
    if (!id) {
        connection.set_json_response(http::status::conflict,
            error_payload(ErrorCode::username_exists, "username already exists"));
        return;
    }

    // 第 4 步：仅回传公开身份；注册成功不等于登录，不签发 Token。
    connection.set_json_response(http::status::created,
        nlohmann::json{{"error", to_int(ErrorCode::success)}, {"msg", "registered"},
                       {"user_id", *id}, {"username", username}});
}

// 查询与密码校验同步运行；MySQL 错误交给路由边界，Redis 错误在签发处转换为 503。
void LogicSystem::handle_login(HttpConnection& connection) {
    namespace http = boost::beast::http;

    // 第 1 步：校验 JSON 类型，拒绝缺失字段或超出既有账号密码范围的输入。
    nlohmann::json input;
    try {
        input = nlohmann::json::parse(connection.request().body());
    } catch (const nlohmann::json::exception&) {
        connection.set_json_response(http::status::bad_request,
            error_payload(ErrorCode::invalid_json, "invalid json"));
        return;
    }
    if (!input.is_object() || !input.contains("username") || !input["username"].is_string()
        || !input.contains("password") || !input["password"].is_string()) {
        connection.set_json_response(http::status::bad_request,
            error_payload(ErrorCode::invalid_login, "username and password must be strings"));
        return;
    }
    const auto& username = input["username"].get_ref<const std::string&>();
    const auto& password = input["password"].get_ref<const std::string&>();
    if (!is_valid_username(username) || password.size() < 8 || password.size() > 128) {
        connection.set_json_response(http::status::bad_request,
            error_payload(ErrorCode::invalid_login, "invalid username or password format"));
        return;
    }

    // 第 2 步：查记录并以原盐重新派生；不存在与错密码使用同一个业务响应。
    const auto user_id = users_.authenticate(username, password);
    if (!user_id) {
        connection.set_json_response(http::status::unauthorized,
            error_payload(ErrorCode::invalid_credentials, "invalid username or password"));
        return;
    }

    // 第 3 步：密码正确后查询租约有效节点；失败不签发 Token，也不回退静态地址。
    std::optional<rpc::ChatNode> chat_server;
    try {
        chat_server = status_client_.get_available();
    } catch (const std::exception& error) {
        std::cerr << "Status gRPC failed: " << error.what() << '\n';
        connection.set_json_response(http::status::service_unavailable,
            error_payload(ErrorCode::chat_service_unavailable, "chat node directory unavailable"));
        return;
    }
    if (!chat_server) {
        connection.set_json_response(http::status::service_unavailable,
            error_payload(ErrorCode::chat_service_unavailable, "no available chat server"));
        return;
    }

    // 第 4 步：目录已选出目标后才签发 Token；无节点时不产生凭据。
    std::string token;
    try {
        token = tokens_.issue(*user_id);
    } catch (const sw::redis::Error&) {
        connection.set_json_response(http::status::service_unavailable,
            error_payload(ErrorCode::storage_unavailable, "authentication storage unavailable"));
        return;
    }
    nlohmann::json response{
        {"error", to_int(ErrorCode::success)}, {"msg", "logged in"},
        {"user_id", *user_id}, {"username", username}, {"token", token},
        {"expires_in", auth::kTokenExpireSeconds}};
    // 客户端用登录响应地址建立原有 TCP 连接并提交 Token。
    response["chat_server"] = {{"host", chat_server->host}, {"port", chat_server->port}};
    connection.set_json_response(http::status::ok, response);
}

// 解析请求体、校验邮箱、保存验证码，并返回开发阶段的联调结果。
void LogicSystem::handle_get_verification_code(HttpConnection& connection) {
    // 第 1 步：解析请求体，解析失败直接返回 400。
    nlohmann::json input;
    std::string email;
    try {
        input = nlohmann::json::parse(connection.request().body());
        email = input.value("email", std::string{});
    } catch (const nlohmann::json::exception&) {
        connection.set_json_response(
            boost::beast::http::status::bad_request,
            error_payload(ErrorCode::invalid_json, "invalid json"));
        return;
    }

    // 第 2 步：检查邮箱格式，避免为无效输入生成验证码。
    if (!is_valid_email(email)) {
        connection.set_json_response(
            boost::beast::http::status::bad_request,
            error_payload(ErrorCode::invalid_email, "invalid email"));
        return;
    }

    // 第 3 步：通过 gRPC 请求验证码，失败时返回服务不可用。
    const auto rpc_result = varify_client_.get_code(email);
    if (rpc_result.error != VarifyClientError::none) {
        std::cerr << "Varify gRPC failed: " << rpc_result.message << '\n';
        connection.set_json_response(
            boost::beast::http::status::service_unavailable,
            error_payload(ErrorCode::storage_unavailable,
                          "verification service unavailable"));
        return;
    }
    if (rpc_result.error_code == to_int(ErrorCode::storage_unavailable)) {
        connection.set_json_response(
            boost::beast::http::status::service_unavailable,
            error_payload(ErrorCode::storage_unavailable, rpc_result.message));
        return;
    }
    if (!rpc_result.accepted) {
        connection.set_json_response(
            boost::beast::http::status::bad_request,
            error_payload(static_cast<ErrorCode>(rpc_result.error_code),
                          rpc_result.message));
        return;
    }
    const auto& code = rpc_result.code;

    // 第 4 步：开发模式把验证码写入日志并返回，供客户端联调。
    // 当前阶段没有 SMTP，先把验证码写入日志并回传给客户端完成联调。
    std::cout << "[dev] verification code for " << email << ": " << code << '\n';
    connection.set_json_response(
        boost::beast::http::status::ok,
        nlohmann::json{{"error", to_int(ErrorCode::success)},
                       {"msg", "verification code generated"},
                       {"email", email},
                       {"code", code},
                       {"expire_seconds", kVerificationExpireSeconds}});
}

// 读取验证码、区分错误类型，并在成功后删除 Redis 记录。
void LogicSystem::handle_verify_verification_code(HttpConnection& connection) {
    // 第 1 步：解析邮箱和验证码，解析失败直接返回 400。
    nlohmann::json input;
    std::string email;
    std::string code;
    try {
        input = nlohmann::json::parse(connection.request().body());
        email = input.value("email", std::string{});
        code = input.value("code", std::string{});
    } catch (const nlohmann::json::exception&) {
        connection.set_json_response(
            boost::beast::http::status::bad_request,
            error_payload(ErrorCode::invalid_json, "invalid json"));
        return;
    }

    // 第 2 步：先校验输入格式，再访问 Redis。
    if (!is_valid_email(email)) {
        connection.set_json_response(
            boost::beast::http::status::bad_request,
            error_payload(ErrorCode::invalid_email, "invalid email"));
        return;
    }
    if (code.size() != 6 ||
        !std::all_of(code.begin(), code.end(), [](unsigned char character) {
            return std::isdigit(character) != 0;
        })) {
        connection.set_json_response(
            boost::beast::http::status::bad_request,
            error_payload(ErrorCode::verification_code_invalid,
                          "invalid verification code"));
        return;
    }

    // 第 3 步：通过 gRPC 请求 VarifyGrpcServer 校验验证码。
    const auto rpc_result = varify_client_.verify_code(email, code);
    if (rpc_result.error != VarifyClientError::none) {
        std::cerr << "Varify gRPC failed: " << rpc_result.message << '\n';
        connection.set_json_response(
            boost::beast::http::status::service_unavailable,
            error_payload(ErrorCode::storage_unavailable,
                          "verification service unavailable"));
        return;
    }
    if (rpc_result.error_code == 1006) {
        connection.set_json_response(
            boost::beast::http::status::bad_request,
            error_payload(ErrorCode::verification_code_expired,
                          rpc_result.message));
        return;
    }
    if (rpc_result.error_code == to_int(ErrorCode::storage_unavailable)) {
        connection.set_json_response(
            boost::beast::http::status::service_unavailable,
            error_payload(ErrorCode::storage_unavailable, rpc_result.message));
        return;
    }
    if (!rpc_result.accepted) {
        connection.set_json_response(
            boost::beast::http::status::bad_request,
            error_payload(static_cast<ErrorCode>(rpc_result.error_code),
                          rpc_result.message));
        return;
    }

    connection.set_json_response(
        boost::beast::http::status::ok,
        nlohmann::json{{"error", to_int(ErrorCode::success)},
                       {"email", email},
                       {"msg", "verification code verified"}});
}

// 账号按 ASCII 检查且区分大小写；与注册时保存的键保持一致。
bool LogicSystem::is_valid_username(std::string_view username) {
    return username.size() >= 3 && username.size() <= 32
        && std::all_of(username.begin(), username.end(), [](unsigned char character) {
            return (character >= 'a' && character <= 'z')
                || (character >= 'A' && character <= 'Z')
                || (character >= '0' && character <= '9') || character == '_';
        });
}

// 使用当前阶段足够的最小规则检查邮箱，不试图实现完整 RFC 邮箱语法。
bool LogicSystem::is_valid_email(std::string_view email) {
    const auto at = email.find('@');
    const auto dot = email.rfind('.');
    return at != std::string_view::npos && at > 0 && dot != std::string_view::npos &&
           dot > at + 1 && dot + 1 < email.size() &&
           std::all_of(email.begin(), email.end(), [](unsigned char character) {
               return !std::isspace(character);
           });
}

} // namespace uuchat::gate
