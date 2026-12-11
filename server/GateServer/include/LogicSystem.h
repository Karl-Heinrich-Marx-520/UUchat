#pragma once

#include "const.h"
#include "VarifyClient.h"
#include "UserStore.h"
#include "TokenStore.h"
#include "StatusClient.h"

#include <boost/beast/http.hpp>

#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace uuchat::gate {

class HttpConnection;

// 处理注册、登录和已冻结的验证码接口；当前由单个 I/O 线程调用。
class LogicSystem final {
public:
    using Handler = std::function<void(HttpConnection&)>;

    // 建立账号存储与目录客户端；节点查询在当前单线程 I/O 同步执行。
    LogicSystem(std::string varify_server_address, const storage::MySqlConfig& mysql_config,
                std::string status_server_address);

    // 根据路径调用 GET 处理函数，返回路径是否存在。
    bool handle_get(std::string_view path, HttpConnection& connection) const;

    // 根据路径调用 POST 处理函数，返回路径是否存在。
    bool handle_post(std::string_view path, HttpConnection& connection);

private:
    // 注册健康检查、账号注册登录和保留的验证码接口。
    void register_handlers();

    // 返回健康检查结果，供客户端和手工检查使用。
    void handle_health(HttpConnection& connection) const;

    // 校验注册输入并持久化账号；当前同步派生密码和执行 SQL，不调用验证码服务。
    void handle_register(HttpConnection& connection);

    // 校验密码、取得有效节点后才签发 Token；目录故障或空目录返回 503。
    void handle_login(HttpConnection& connection);

    // 解析邮箱、生成验证码并保存开发阶段的验证码记录。
    void handle_get_verification_code(HttpConnection& connection);

    // 读取并校验验证码；成功后删除 Redis 记录，形成一次性消费。
    void handle_verify_verification_code(HttpConnection& connection);

    // 判断字符串是否满足当前阶段所需的最小邮箱格式。
    static bool is_valid_email(std::string_view email);

    // 注册和登录共用账号字符及长度规则，避免两个入口接受不同账号格式。
    static bool is_valid_username(std::string_view username);

    std::unordered_map<std::string, Handler> get_handlers_;
    std::unordered_map<std::string, Handler> post_handlers_;
    VarifyClient varify_client_;
    UserStore users_;
    auth::TokenStore tokens_;
    // GateServer 独立持有目录客户端，与 ChatServer 共用实现和 RPC DLL。
    rpc::StatusClient status_client_;
};

} // namespace uuchat::gate
