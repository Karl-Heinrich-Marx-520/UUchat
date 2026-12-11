#pragma once

#include "NodeDirectory.h"
#include "SessionDirectory.h"

#include "status.grpc.pb.h"

namespace uuchat::status {

// 将 gRPC 请求映射到 Redis 节点与 Session 目录，并把存储故障转换为 RPC 状态。
class StatusServiceImpl final : public StatusService::Service {
public:
    // 借用两个目录；main 保证它们在 RPC 服务停止后才销毁。
    StatusServiceImpl(NodeDirectory& nodes, SessionDirectory& sessions);

    // 首次登记和周期续租共用入口。
    grpc::Status RenewNode(grpc::ServerContext* context,
                           const NodeRequest* request,
                           NodeReply* reply) override;
    // 正常退出时删除指定实例。
    grpc::Status RemoveNode(grpc::ServerContext* context,
                            const NodeRequest* request,
                            NodeReply* reply) override;
    // 从尚未过期的节点中轮询分配地址。
    grpc::Status GetAvailableNode(grpc::ServerContext* context,
                                  const NodeRequest* request,
                                  NodeReply* reply) override;
    // 创建或刷新用户在指定 ChatServer 上的 Session 租约。
    grpc::Status RenewSession(grpc::ServerContext* context,
                              const SessionRequest* request,
                              SessionReply* reply) override;
    // 精确注销单个连接位置。
    grpc::Status RemoveSession(grpc::ServerContext* context,
                               const SessionRequest* request,
                               SessionReply* reply) override;
    // 返回用户当前仍有效的全部跨实例连接位置。
    grpc::Status GetUserSessions(grpc::ServerContext* context,
                                 const SessionRequest* request,
                                 SessionLocationsReply* reply) override;

private:
    // 节点登记 RPC 必须携带稳定实例 ID 和有效的可连接地址。
    grpc::Status read_node(const NodeRequest& request, ChatNode& node) const;
    // Session 位置请求要求正用户 ID，以及非空且不含分隔符的实例和 Session ID。
    grpc::Status read_session(const SessionRequest& request,
                              std::int64_t& user_id,
                              SessionPosition& location) const;
    // 将目录结果写入 protobuf 响应，未找到节点时 available 为 false。
    void write_node(const ChatNode& node, NodeReply& reply) const;
    // 把目录中的普通值对象追加到 protobuf 重复字段。
    void write_sessions(const std::vector<SessionPosition>& locations,
                        SessionLocationsReply& reply) const;

    NodeDirectory& nodes_;
    SessionDirectory& sessions_;
};

} // namespace uuchat::status
