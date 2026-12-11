#include "StatusService.h"

#include <sw/redis++/redis++.h>

#include <limits>

namespace uuchat::status {

// 服务对象借用 main 中的目录；两者生命周期覆盖 gRPC 服务运行期。
StatusServiceImpl::StatusServiceImpl(NodeDirectory& nodes, SessionDirectory& sessions)
    : nodes_(nodes), sessions_(sessions) {}

// 登记或续期节点租约；同一 RPC 可用于首次上线和周期心跳。
grpc::Status StatusServiceImpl::RenewNode(grpc::ServerContext*, const NodeRequest* request,
                                      NodeReply* reply) {
    ChatNode node;
    const auto valid = read_node(*request, node);
    if (!valid.ok()) return valid;
    try {
        nodes_.renew(node);
        write_node(node, *reply);
        return grpc::Status::OK;
    } catch (const sw::redis::Error& error) {
        return {grpc::StatusCode::UNAVAILABLE, error.what()};
    }
}

// 停止时按实例 ID 注销；重复调用仍得到成功结果。
grpc::Status StatusServiceImpl::RemoveNode(grpc::ServerContext*, const NodeRequest* request,
                                       NodeReply* reply) {
    if (request->instance_id().empty()) {
        return {grpc::StatusCode::INVALID_ARGUMENT, "instance_id is required"};
    }
    try {
        nodes_.remove(request->instance_id());
        reply->set_available(false);
        return grpc::Status::OK;
    } catch (const sw::redis::Error& error) {
        return {grpc::StatusCode::UNAVAILABLE, error.what()};
    }
}

// 返回一个尚未过期的节点；没有可用节点是正常业务结果，不是 RPC 故障。
grpc::Status StatusServiceImpl::GetAvailableNode(grpc::ServerContext*, const NodeRequest*,
                                             NodeReply* reply) {
    try {
        const auto node = nodes_.get_available();
        if (node) write_node(*node, *reply);
        return grpc::Status::OK;
    } catch (const sw::redis::Error& error) {
        return {grpc::StatusCode::UNAVAILABLE, error.what()};
    }
}

// 校验 Session 身份字段后刷新目录租约；RPC 成功即表示写入完成。
grpc::Status StatusServiceImpl::RenewSession(grpc::ServerContext*,
                                             const SessionRequest* request,
                                             SessionReply*) {
    std::int64_t user_id = 0;
    SessionPosition location;
    const auto valid = read_session(*request, user_id, location);
    if (!valid.ok()) return valid;
    try {
        sessions_.renew(user_id, location);
        return grpc::Status::OK;
    } catch (const sw::redis::Error& error) {
        return {grpc::StatusCode::UNAVAILABLE, error.what()};
    }
}

// 精确注销一个 Session；重复注销仍然成功。
grpc::Status StatusServiceImpl::RemoveSession(grpc::ServerContext*,
                                              const SessionRequest* request,
                                              SessionReply*) {
    std::int64_t user_id = 0;
    SessionPosition location;
    const auto valid = read_session(*request, user_id, location);
    if (!valid.ok()) return valid;
    try {
        sessions_.remove(user_id, location);
        return grpc::Status::OK;
    } catch (const sw::redis::Error& error) {
        return {grpc::StatusCode::UNAVAILABLE, error.what()};
    }
}

// 只查询有效租约；空重复字段表示当前无在线连接，RPC 状态表示查询故障。
grpc::Status StatusServiceImpl::GetUserSessions(grpc::ServerContext*,
                                                const SessionRequest* request,
                                                SessionLocationsReply* reply) {
    if (request->user_id() <= 0) {
        return {grpc::StatusCode::INVALID_ARGUMENT, "positive user_id is required"};
    }
    try {
        write_sessions(sessions_.find(request->user_id()), *reply);
        return grpc::Status::OK;
    } catch (const sw::redis::Error& error) {
        return {grpc::StatusCode::UNAVAILABLE, error.what()};
    }
}

// 校验地址字段并转换 protobuf 的无符号端口为项目节点结构。
grpc::Status StatusServiceImpl::read_node(const NodeRequest& request, ChatNode& node) const {
    if (request.instance_id().empty() || request.host().empty()
        || request.port() == 0 || request.port() > std::numeric_limits<std::uint16_t>::max()) {
        return {grpc::StatusCode::INVALID_ARGUMENT,
                "instance_id, host, and port in range 1..65535 are required"};
    }
    node = {request.instance_id(), request.host(), static_cast<std::uint16_t>(request.port())};
    return grpc::Status::OK;
}

// protobuf 的默认空字段统一视为无效登记，避免形成无法精确注销的租约成员。
grpc::Status StatusServiceImpl::read_session(const SessionRequest& request,
                                             std::int64_t& user_id,
                                             SessionPosition& location) const {
    const auto& instance_id = request.instance_id();
    const auto& session_id = request.session_id();
    if (request.user_id() <= 0 || instance_id.empty() || session_id.empty()
        || instance_id.find(':') != std::string::npos
        || session_id.find(':') != std::string::npos) {
        return {grpc::StatusCode::INVALID_ARGUMENT,
                "positive user_id and nonempty instance_id/session_id without ':' are required"};
    }
    user_id = request.user_id();
    location = {request.instance_id(), request.session_id()};
    return grpc::Status::OK;
}

// protobuf 响应只暴露可供 GateServer 返回给客户端的节点地址。
void StatusServiceImpl::write_node(const ChatNode& node, NodeReply& reply) const {
    reply.set_available(true);
    reply.set_instance_id(node.instance_id);
    reply.set_host(node.host);
    reply.set_port(node.port);
}

// 逐项复制普通目录值，不让 Redis 或内部容器类型穿过 RPC 边界。
void StatusServiceImpl::write_sessions(const std::vector<SessionPosition>& locations,
                                       SessionLocationsReply& reply) const {
    for (const auto& location : locations) {
        auto* item = reply.add_sessions();
        item->set_instance_id(location.instance_id);
        item->set_session_id(location.session_id);
    }
}

} // namespace uuchat::status
