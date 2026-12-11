#ifndef CHATCONNECTION_H
#define CHATCONNECTION_H

#include "chatmessage.h"
#include "chatconversation.h"
#include "friendapplication.h"
#include "friendcontact.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVector>

#include <optional>

class QTcpSocket;
class QTimer;

// 登录窗口拥有此对象；socket 和状态只由 Qt UI 线程访问，不另开网络线程。
class ChatConnection final : public QObject
{
    Q_OBJECT

public:
    // socket 由本对象的 QObject 父子关系管理，地址取自可执行文件旁的配置。
    explicit ChatConnection(QObject* parent = nullptr);

    // HTTP 登录成功后传入凭据和可选路由；未提供路由时用客户端旧配置。
    void start(qint64 user_id, const QString& token,
               const QString& chat_host = {}, quint16 chat_port = 0);

    // 主动断开并清除本次凭据，通知界面恢复登录。
    void disconnect_from_server();

    // 只允许已认证连接发送回显；Qt socket 自己拥有待发送字节。
    void send_echo(const QString& text);

    // 2022 没有请求序号，因此一次只等待一条发送结果；失败由信号说明原因。
    bool send_message(qint64 recipient_id, const QString& text);

    // 从本次登录已完成的页游标继续补读；同一时间只允许一个分页链。
    void sync_inbox();
    // 每次从 0 刷新最近会话并自动分页；与收件补读及历史查询各有独立进度。
    void sync_conversations();

    // 从 0 刷新申请并自动分页，更新已有状态；全连接一次只运行一个查询链。
    void sync_friend_requests();
    // 从 0 查询真实好友；在途刷新只记录重查意图，完整成功后才发布列表。
    void sync_friend_list();
    // 一次等待一个提交结果；不影响消息发送、列表刷新和实时通知。
    bool submit_friend_request(qint64 peer_id, const QString& greeting);
    // 全连接一次处理一条申请；收到成功确认前不改变页面中的业务状态。
    bool decide_friend_request(qint64 application_id, bool accept);
    // 全连接一次等待一个精确搜索结果；类型明确区分 ID 与数字用户名。
    bool search_user(const QString& type, const QString& query);
    // 查询并订阅当前对象；0 取消订阅，一次等待一个结果，切换时只保留最新目标。
    void query_peer_status(qint64 peer_id);

    // 全连接最多等待一条历史结果；2099 只有请求类型，不能同时区分多条历史请求。
    bool read_history(qint64 peer_id, qint64 before_message_id);
    // 供页面禁用重复提交；不影响发送消息或收件补读。
    bool is_history_loading() const;

    // 表示已收到认证成功响应，不等同于 socket 已连接。
    bool is_authenticated() const;

signals:
    void authenticating();
    void authenticated(qint64 user_id);
    void echo_received(const QString& text);
    // 2022 确认当前发送；2023 只同步完整消息，不改变在途发送状态。
    void message_saved(const ChatMessage& message);
    void message_synced(const ChatMessage& message);
    // 页面数据与实时推送分开通知，由界面按消息 ID 合并。
    void inbox_sync_started();
    void inbox_page_received(const QVector<ChatMessage>& messages);
    void inbox_sync_finished();
    void inbox_sync_failed(const QString& reason);
    void conversations_sync_started();
    void conversations_page_received(const QVector<ChatConversation>& conversations);
    void conversations_sync_finished();
    void conversations_sync_failed(const QString& reason);
    void history_page_received(qint64 peer_id, const QVector<ChatMessage>& messages,
                               qint64 next_before_message_id, bool has_more);
    void history_failed(qint64 peer_id, const QString& reason);
    void friend_application_received(const FriendApplication& application);
    void friend_sync_started();
    void friend_sync_finished();
    void friend_sync_failed(const QString& reason);
    void friend_list_sync_started();
    void friend_list_received(const QVector<FriendContact>& friends);
    void friend_list_sync_failed(const QString& reason);
    void friend_request_submitted(qint64 peer_id, qint64 application_id, const QString& status);
    void friend_request_failed(const QString& reason);
    void friend_decision_started();
    void friend_decision_finished(const QString& message);
    void user_search_started();
    void user_search_finished(bool found, qint64 user_id, const QString& username);
    void user_search_failed(const QString& reason);
    // 快照与主动推送复用；服务端 online=null 通过 failed 表示未知，连接仍可使用。
    void peer_status_received(qint64 peer_id, bool online);
    void peer_status_failed(qint64 peer_id, const QString& reason);
    // 发送业务失败可在当前连接重试，与 failed 表示的连接失败分开。
    void message_rejected(const QString& reason);
    void failed(const QString& message);
    void disconnected();

private:
    enum class State { Disconnected, Connecting, Authenticating, Authenticated };

    // 追加本次可读字节，保留半帧并按顺序处理完整帧。
    void read_frames();

    // 区分认证、业务响应、主动推送和分页；2023、2053、2073、2133 没有 error 字段。
    void handle_frame(quint16 id, const QJsonObject& response);

    // 结束当前查询后发布结果或错误，再提交切换期间留下的最新目标。
    void finish_peer_status(bool online, const QString& error = {});

    // 读取当前游标之后的下一页，不等待响应，不修改游标。
    void request_inbox_page();

    // 完整校验一页后才发布数据并推进游标；has_more 决定是否继续。
    void handle_inbox_page(const QJsonObject& response);
    // 只提交当前最近会话游标，响应到达前不改变它。
    void request_conversations_page();
    // 按最后消息 ID 倒序校验整页，再发布独立会话数据。
    void handle_conversations_page(const QJsonObject& response);

    // 校验降序记录与原请求，再把双方历史转换成现有消息模型；一次只返回一页。
    void handle_history_page(const QJsonObject& response);

    // 逐页推进只由成功的 2062 决定，2053 不访问查询游标。
    void request_friend_page();
    // 完整校验页面后才发布数据，避免半页失败却推进进度。
    void handle_friend_page(const QJsonObject& response);
    // 与申请分页分开；新关系可能落在当前用户 ID 游标之前，需完整重查。
    void request_friend_list_page();
    void handle_friend_list_page(const QJsonObject& response);
    // 页面与推送共用字段转换；无效数据由调用边界结束连接。
    std::optional<FriendApplication> parse_friend_application(const QJsonObject& row) const;

    // 按大端 uint16 ID、uint16 长度编码；返回是否成功交给 Qt 发送缓冲。
    bool send_frame(quint16 id, const QJsonObject& body);

    // 先清状态再 abort，避免同步断开信号重复通知界面。
    void reset();

    // 将网络、协议或认证失败转换成一次界面通知，允许重新登录。
    void fail(const QString& message);

    QTcpSocket* socket_;
    // 仅认证成功后启动；reset 停止，随 QObject 父对象销毁。
    QTimer* heartbeat_timer_;
    // 独立于发送心跳；只由 UI 线程记录已接受的完整响应并检查无响应期限。
    QTimer* response_timer_;
    QElapsedTimer last_response_;
    QString default_host_;
    quint16 default_port_ = 0;
    State state_ = State::Disconnected;
    qint64 user_id_ = 0;
    QString token_;
    QByteArray receive_buffer_;
    // 只保留当前等待 2022 的消息；收到结果或连接结束后清除。
    std::optional<ChatMessage> pending_message_;
    // 结果未知时保留同一请求 ID 和正文，重新登录后可安全重试。
    QString pending_request_id_;
    std::optional<ChatMessage> retry_message_;
    // 加载当前账号的未确认发送；不同账号各自隔离。
    void load_pending_send();
    // 将未确认请求持久化或在确认后删除；失败时不发起新请求。
    bool save_pending_send();
    // 复用已保存的请求 ID 发送，不生成新标识。
    bool send_pending_message();
    // 仅成功的 2032 推进游标；实时推送不访问它，新登录归零。
    qint64 inbox_cursor_ = 0;
    bool inbox_syncing_ = false;
    qint64 conversations_cursor_ = 0;
    bool conversations_syncing_ = false;
    struct HistoryRequest {
        qint64 peer_id;
        qint64 before_message_id;
    };
    std::optional<HistoryRequest> pending_history_;
    qint64 friend_cursor_ = 0;
    bool friend_syncing_ = false;
    qint64 friend_list_cursor_ = 0;
    bool friend_list_syncing_ = false;
    bool friend_list_refresh_pending_ = false;
    QVector<FriendContact> pending_friends_;
    std::optional<qint64> pending_friend_peer_;
    std::optional<qint64> pending_status_peer_;
    std::optional<qint64> queued_status_peer_;
    struct FriendDecision {
        qint64 application_id;
        bool accept;
    };
    std::optional<FriendDecision> pending_friend_decision_;
    struct UserSearch {
        QString type;
        QString query;
    };
    std::optional<UserSearch> pending_user_search_;
};

#endif // CHATCONNECTION_H
