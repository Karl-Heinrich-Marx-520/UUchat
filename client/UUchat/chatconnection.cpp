#include "chatconnection.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSettings>
#include <QTcpSocket>
#include <QTimer>
#include <QUuid>
#include <QtEndian>

namespace {
constexpr quint16 kEchoRequest = 2001;
constexpr quint16 kEchoResponse = 2002;
constexpr quint16 kAuthenticateRequest = 2011;
constexpr quint16 kAuthenticateResponse = 2012;
constexpr quint16 kSendMessageRequest = 2021;
constexpr quint16 kSendMessageResponse = 2022;
constexpr quint16 kMessageNotification = 2023;
constexpr quint16 kReadMessagesRequest = 2031;
constexpr quint16 kReadMessagesResponse = 2032;
constexpr quint16 kReadHistoryRequest = 2041;
constexpr quint16 kReadHistoryResponse = 2042;
constexpr quint16 kSubmitFriendRequest = 2051;
constexpr quint16 kSubmitFriendResponse = 2052;
constexpr quint16 kFriendNotification = 2053;
constexpr quint16 kReadFriendRequest = 2061;
constexpr quint16 kReadFriendResponse = 2062;
constexpr quint16 kDecideFriendRequest = 2071;
constexpr quint16 kDecideFriendResponse = 2072;
constexpr quint16 kFriendDecisionNotification = 2073;
constexpr quint16 kReadFriendsRequest = 2081;
constexpr quint16 kReadFriendsResponse = 2082;
constexpr quint16 kErrorResponse = 2099;
constexpr quint16 kSearchUserRequest = 2101;
constexpr quint16 kSearchUserResponse = 2102;
constexpr quint16 kReadConversationsRequest = 2111;
constexpr quint16 kReadConversationsResponse = 2112;
constexpr quint16 kHeartbeatRequest = 2121;
constexpr quint16 kHeartbeatResponse = 2122;
constexpr quint16 kQueryOnlineRequest = 2131;
constexpr quint16 kQueryOnlineResponse = 2132;
constexpr quint16 kPeerPresenceChanged = 2133;
constexpr qsizetype kHeaderSize = 4;
constexpr qsizetype kMaxBodyLength = 1024;
constexpr int kServerResponseTimeoutMs = 45000;
}

// 所有 socket 信号使用 this 作为接收上下文，对象销毁后自动断开。
ChatConnection::ChatConnection(QObject* parent)
    : QObject(parent), socket_(new QTcpSocket(this)), heartbeat_timer_(new QTimer(this)),
      response_timer_(new QTimer(this))
{
    QSettings settings(QCoreApplication::applicationDirPath() + "/config.ini",
                       QSettings::IniFormat);
    default_host_ = settings.value("ChatServer/host", "127.0.0.1").toString();
    default_port_ = settings.value("ChatServer/port", 14514).value<quint16>();

    // 心跳与界面事件共用 UI 线程，不依赖用户是否正在输入或加载业务页面。
    heartbeat_timer_->setInterval(15000);
    connect(heartbeat_timer_, &QTimer::timeout, this, [this] {
        if (is_authenticated()) {
            send_frame(kHeartbeatRequest, QJsonObject{});
        }
    });

    // 每次仅保持一个期限等待；收帧只更新时间，到期再按实际剩余时间续挂。
    response_timer_->setSingleShot(true);
    response_timer_->setTimerType(Qt::PreciseTimer);
    connect(response_timer_, &QTimer::timeout, this, [this] {
        if (!is_authenticated()) return;
        const auto remaining = kServerResponseTimeoutMs - last_response_.elapsed();
        if (remaining <= 0) {
            fail(tr("ChatServer 已连续 45 秒无响应，连接已断开，请重新登录。"));
            return;
        }
        response_timer_->start(static_cast<int>(remaining));
    });

    connect(socket_, &QTcpSocket::connected, this, [this] {
        state_ = State::Authenticating;
        emit authenticating();
        send_frame(kAuthenticateRequest,
                   QJsonObject{{"user_id", user_id_}, {"token", token_}});
    });
    connect(socket_, &QTcpSocket::readyRead, this, &ChatConnection::read_frames);
    connect(socket_, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
        fail(tr("ChatServer 连接失败：%1").arg(socket_->errorString()));
    });
    connect(socket_, &QTcpSocket::disconnected, this, [this] {
        if (state_ == State::Disconnected) {
            return;
        }
        reset();
        emit disconnected();
    });
}

// start 不阻塞等待连接；connected 信号负责继续认证。
void ChatConnection::start(qint64 user_id, const QString& token,
                           const QString& chat_host, quint16 chat_port)
{
    reset();
    user_id_ = user_id;
    load_pending_send();
    token_ = token;
    state_ = State::Connecting;
    const auto& host = chat_host.isEmpty() ? default_host_ : chat_host;
    const auto port = chat_port == 0 ? default_port_ : chat_port;
    socket_->connectToHost(host, port);
}

// 主动退出清理本条连接；不撤销 Redis 中的登录 Token。
void ChatConnection::disconnect_from_server()
{
    reset();
    emit disconnected();
}

// 认证成功之后才提交普通业务。
void ChatConnection::send_echo(const QString& text)
{
    if (is_authenticated()) {
        send_frame(kEchoRequest, QJsonObject{{"text", text}});
    }
}

// 排队仅保留最新意图；0 也必须经过队列，防止旧查询重新建立已取消的订阅。
void ChatConnection::query_peer_status(qint64 peer_id)
{
    if (!is_authenticated() || peer_id < 0) return;
    if (pending_status_peer_) {
        queued_status_peer_ = peer_id;
        return;
    }
    pending_status_peer_ = peer_id;
    send_frame(kQueryOnlineRequest, QJsonObject{{"peer_id", peer_id}});
}

// 查询响应含 peer_id，错误只有请求类型；两者都结束唯一在途状态。
void ChatConnection::finish_peer_status(bool online, const QString& error)
{
    const auto peer_id = *pending_status_peer_;
    const auto next = queued_status_peer_;
    pending_status_peer_.reset();
    queued_status_peer_.reset();
    if (error.isEmpty()) emit peer_status_received(peer_id, online);
    else emit peer_status_failed(peer_id, error);
    if (next) query_peer_status(*next);
}

// 保存请求上下文以解释不含接收方和正文的 2022，UI 不需要接触协议编号。
bool ChatConnection::send_message(qint64 recipient_id, const QString& text)
{
    if (!is_authenticated() || pending_message_) {
        return false;
    }
    if (recipient_id <= 0 || text.trimmed().isEmpty()) {
        emit message_rejected(tr("请填写有效的接收方用户 ID 和非空正文。"));
        return false;
    }
    if (retry_message_ && (retry_message_->recipient_id != recipient_id || retry_message_->text != text)) {
        emit message_rejected(tr("上一条消息结果未知，请先重新登录以确认。"));
        return false;
    }
    if (!retry_message_) {
        retry_message_ = ChatMessage{0, user_id_, recipient_id, text, ChatMessage::Status::Saved};
        pending_request_id_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (!save_pending_send()) {
            retry_message_.reset(); pending_request_id_.clear();
            emit message_rejected(tr("无法保存发送记录，请检查程序目录写入权限。"));
            return false;
        }
    }
    return send_pending_message();
}

// 逐条加载当前账号的未确认消息，进程或连接中断后仍可复用原请求 ID。
void ChatConnection::load_pending_send()
{
    retry_message_.reset(); pending_request_id_.clear();
    QSettings settings(QCoreApplication::applicationDirPath() + "/pending-sends.ini", QSettings::IniFormat);
    settings.beginGroup(QString::number(user_id_));
    const auto requests = settings.childGroups();
    if (requests.isEmpty()) return;
    pending_request_id_ = requests.front();
    settings.beginGroup(pending_request_id_);
    if (!pending_request_id_.isEmpty()) {
        retry_message_ = ChatMessage{0, user_id_, settings.value("recipient_id").toLongLong(),
                                     settings.value("text").toString(), ChatMessage::Status::Saved};
    }
}

// 持久化先于网络发送，删除只在收到可确认结果后执行。
bool ChatConnection::save_pending_send()
{
    QSettings settings(QCoreApplication::applicationDirPath() + "/pending-sends.ini", QSettings::IniFormat);
    settings.beginGroup(QString::number(user_id_));
    settings.beginGroup(pending_request_id_);
    if (retry_message_) {
        settings.setValue("recipient_id", retry_message_->recipient_id);
        settings.setValue("text", retry_message_->text);
    } else {
        settings.remove("");
    }
    settings.sync();
    return settings.status() == QSettings::NoError;
}

// 只允许一条在途消息；失败后请求记录仍保留。
bool ChatConnection::send_pending_message()
{
    pending_message_ = retry_message_;
    return send_frame(kSendMessageRequest, QJsonObject{{"recipient_id", retry_message_->recipient_id},
        {"text", retry_message_->text}, {"request_id", pending_request_id_}});
}

// 保留已完成页面的游标供失败重试；新登录会由 reset 从 0 开始。
void ChatConnection::sync_inbox()
{
    if (!is_authenticated() || inbox_syncing_) {
        return;
    }
    inbox_syncing_ = true;
    emit inbox_sync_started();
    request_inbox_page();
}

// 条数只是上限，服务端还会按 1024 字节帧体截页，因此不能靠条数判断结束。
void ChatConnection::request_inbox_page()
{
    send_frame(kReadMessagesRequest,
               QJsonObject{{"after_message_id", inbox_cursor_}, {"limit", 20}});
}

// 动态列表刷新必须从最新项重新开始；已发布页面保留在界面和本地缓存。
void ChatConnection::sync_conversations()
{
    if (!is_authenticated() || conversations_syncing_) return;
    conversations_cursor_ = 0;
    conversations_syncing_ = true;
    emit conversations_sync_started();
    request_conversations_page();
}

// 只发送当前查询游标，实时消息和本地缓存不会修改它。
void ChatConnection::request_conversations_page()
{
    send_frame(kReadConversationsRequest,
               QJsonObject{{"before_message_id", conversations_cursor_}, {"limit", 20}});
}

// 每次完整刷新从 0 开始，不清除界面现有记录，失败后仍能查看与重试。
void ChatConnection::sync_friend_requests()
{
    if (!is_authenticated() || friend_syncing_) return;
    friend_cursor_ = 0;
    friend_syncing_ = true;
    emit friend_sync_started();
    request_friend_page();
}

// 一次只运行一条查询链；在途收到同意结果时合并为一次从头重查。
void ChatConnection::sync_friend_list()
{
    if (!is_authenticated()) return;
    if (friend_list_syncing_) {
        friend_list_refresh_pending_ = true;
        return;
    }
    friend_list_cursor_ = 0;
    pending_friends_.clear();
    friend_list_syncing_ = true;
    emit friend_list_sync_started();
    request_friend_list_page();
}

// 好友和申请使用不同协议及游标，不能拿申请 ID 当对方用户 ID。
void ChatConnection::request_friend_list_page()
{
    send_frame(kReadFriendsRequest, QJsonObject{{"after_peer_id", friend_list_cursor_}, {"limit", 20}});
}

// 查询和提交共享连接，使用不同请求类型匹配各自错误。
bool ChatConnection::submit_friend_request(qint64 peer_id, const QString& greeting)
{
    if (!is_authenticated() || pending_friend_peer_) return false;
    const QJsonObject body{{"peer_id", peer_id}, {"greeting", greeting}};
    if (peer_id <= 0 || peer_id == user_id_ || greeting.toUtf8().size() > 256
        || QJsonDocument(body).toJson(QJsonDocument::Compact).size() > kMaxBodyLength) {
        emit friend_request_failed(tr("请填写其他用户 ID，验证消息最多 256 个 UTF-8 字节且编码后不得超长。"));
        return false;
    }
    pending_friend_peer_ = peer_id;
    return send_frame(kSubmitFriendRequest, body);
}

// 与提交、分页各有独立在途状态；确认前只通知界面等待，不预设处理成功。
bool ChatConnection::decide_friend_request(qint64 application_id, bool accept)
{
    if (!is_authenticated() || pending_friend_decision_ || application_id <= 0) return false;
    pending_friend_decision_ = FriendDecision{application_id, accept};
    emit friend_decision_started();
    return send_frame(kDecideFriendRequest, QJsonObject{
        {"application_id", application_id}, {"action", accept ? "accept" : "reject"}});
}

// 保存查询条件供成功响应匹配；输入错误与业务错误均允许保留当前连接重试。
bool ChatConnection::search_user(const QString& type, const QString& query)
{
    if (!is_authenticated() || pending_user_search_) return false;
    bool valid_id = false;
    const auto id = query.toLongLong(&valid_id);
    const QJsonObject body{{"type", type}, {"query", query}};
    if ((type == "id" && (!valid_id || id <= 0
            || query.isEmpty() || query.contains(QRegularExpression("[^0-9]"))))
        || (type == "username" && (query.isEmpty() || query.toUtf8().size() > 32))
        || (type != "id" && type != "username")
        || QJsonDocument(body).toJson(QJsonDocument::Compact).size() > kMaxBodyLength) {
        emit user_search_failed(tr("请输入正整数用户 ID，或不超过 32 字节的完整用户名。"));
        return false;
    }
    pending_user_search_ = UserSearch{type, query};
    emit user_search_started();
    return send_frame(kSearchUserRequest, body);
}

// 服务端有字节截页，不能根据条数决定是否继续。
void ChatConnection::request_friend_page()
{
    send_frame(kReadFriendRequest, QJsonObject{{"after_application_id", friend_cursor_}, {"limit", 20}});
}

// 页面持有长期游标，连接仅保存当前请求，供响应匹配与错误归属使用。
bool ChatConnection::read_history(qint64 peer_id, qint64 before_message_id)
{
    if (!is_authenticated() || pending_history_ || peer_id <= 0 || before_message_id < 0) {
        return false;
    }
    pending_history_ = HistoryRequest{peer_id, before_message_id};
    return send_frame(kReadHistoryRequest, QJsonObject{
        {"peer_id", peer_id}, {"before_message_id", before_message_id}, {"limit", 20}});
}

// optional 表示本连接是否还有尚未收到结果的历史请求。
bool ChatConnection::is_history_loading() const
{
    return pending_history_.has_value();
}

// 以认证响应驱动的状态为准，不能仅检查 socket 的 ConnectedState。
bool ChatConnection::is_authenticated() const
{
    return state_ == State::Authenticated;
}

// 一次 readyRead 可以含半帧或多帧；完整正文复制出来后才移动剩余字节。
void ChatConnection::read_frames()
{
    receive_buffer_.append(socket_->readAll());
    while (receive_buffer_.size() >= kHeaderSize) {
        // 第 1 步：只读完整帧头；长度非法时终止这条连接。
        const auto id = qFromBigEndian<quint16>(receive_buffer_.constData());
        const auto length = qFromBigEndian<quint16>(receive_buffer_.constData() + 2);
        if (id == 0 || length == 0 || length > kMaxBodyLength) {
            fail(tr("ChatServer 返回了非法 ILV 帧。"));
            return;
        }
        const auto frame_size = kHeaderSize + length;
        if (receive_buffer_.size() < frame_size) {
            return;
        }

        // 第 2 步：取出一帧，后续帧留在缓冲区；JSON 错误在协议边界结束连接。
        const auto document = QJsonDocument::fromJson(
            receive_buffer_.mid(kHeaderSize, length));
        receive_buffer_.remove(0, frame_size);
        if (!document.isObject()) {
            fail(tr("ChatServer 响应不是有效 JSON 对象。"));
            return;
        }
        handle_frame(id, document.object());
        if (state_ == State::Disconnected) {
            return;
        }
        // ILV、JSON 和当前响应均已通过现有处理；半帧与发送动作不能证明服务端存活。
        if (is_authenticated()) {
            last_response_.restart();
        }
    }
}

// 业务错误保持界面可重试；成功认证后清除本地 Token，仅保留连接身份。
void ChatConnection::handle_frame(quint16 id, const QJsonObject& response)
{
    const auto error = response.value("error").toInt(-1);
    if (id == kErrorResponse) {
        if (is_authenticated() && pending_status_peer_
            && response.value("request_id").toInt() == kQueryOnlineRequest) {
            finish_peer_status(false, tr("在线状态查询失败：%1").arg(response.value("msg").toString()));
            return;
        }
        if (is_authenticated() && conversations_syncing_
            && response.value("request_id").toInt() == kReadConversationsRequest) {
            conversations_syncing_ = false;
            emit conversations_sync_failed(tr("会话刷新失败，已保留现有会话；可重试。%1").arg(
                response.value("msg").toString(tr("未知错误"))));
            return;
        }
        if (is_authenticated() && pending_user_search_
            && response.value("request_id").toInt() == kSearchUserRequest) {
            pending_user_search_.reset();
            emit user_search_failed(tr("用户搜索失败：%1；可重试。").arg(
                response.value("msg").toString(tr("未知错误"))));
            return;
        }
        if (is_authenticated() && friend_list_syncing_
            && response.value("request_id").toInt() == kReadFriendsRequest) {
            friend_list_syncing_ = false;
            friend_list_refresh_pending_ = false;
            pending_friends_.clear();
            emit friend_list_sync_failed(tr("好友列表刷新失败：%1；可点击刷新好友重试。").arg(
                response.value("msg").toString(tr("未知错误"))));
            return;
        }
        if (is_authenticated() && pending_friend_decision_
            && response.value("request_id").toInt() == kDecideFriendRequest) {
            pending_friend_decision_.reset();
            QString message;
            switch (error) {
            case 1011: message = tr("存储暂不可用，可重试；若结果不确定，请先刷新确认。"); break;
            case 1012: message = tr("收到的申请不存在，请刷新列表。"); break;
            case 1013: message = tr("申请已被处理为另一结果，请刷新列表。"); break;
            default: message = tr("处理失败：%1").arg(response.value("msg").toString());
            }
            emit friend_decision_finished(message);
            return;
        }
        if (is_authenticated() && friend_syncing_
            && response.value("request_id").toInt() == kReadFriendRequest) {
            friend_syncing_ = false;
            emit friend_sync_failed(tr("好友通知刷新失败：%1；可点击刷新重试。").arg(
                response.value("msg").toString(tr("未知错误"))));
            return;
        }
        if (is_authenticated() && pending_friend_peer_
            && response.value("request_id").toInt() == kSubmitFriendRequest) {
            pending_friend_peer_.reset();
            emit friend_request_failed(tr("好友申请失败：%1").arg(
                response.value("msg").toString(tr("未知错误"))));
            return;
        }
        // 历史失败只释放在途请求；页面保留原游标和已加载的内容供重试。
        if (is_authenticated() && pending_history_
            && response.value("request_id").toInt() == kReadHistoryRequest) {
            const auto peer = pending_history_->peer_id;
            pending_history_.reset();
            emit history_failed(peer, tr("历史加载失败：%1；可点击重试。").arg(
                response.value("msg").toString(tr("未知错误"))));
            return;
        }
        // 读取业务失败只停止补读，保留已完成的游标、消息和认证连接。
        if (is_authenticated() && inbox_syncing_
            && response.value("request_id").toInt() == kReadMessagesRequest) {
            inbox_syncing_ = false;
            emit inbox_sync_failed(tr("收件消息补读失败：%1；可点击补读重试。").arg(
                response.value("msg").toString(tr("未知错误"))));
            return;
        }
        if (is_authenticated() && pending_message_
            && response.value("request_id").toInt() == kSendMessageRequest) {
            pending_message_.reset();
            if (error != 1009) {
                retry_message_.reset(); save_pending_send(); pending_request_id_.clear();
            }
            QString reason;
            switch (error) {
            case 1004: reason = tr("消息过长，请缩短后重试。"); break;
            case 1009: reason = tr("消息存储暂不可用，请稍后重试。"); break;
            case 1010: reason = tr("接收方用户不存在，请检查用户 ID。"); break;
            default:
                reason = tr("服务器拒绝发送：%1").arg(
                    response.value("msg").toString(tr("未知错误")));
            }
            emit message_rejected(reason);
            return;
        }
        fail(tr("ChatServer 拒绝请求：%1").arg(
            response.value("msg").toString(tr("未知错误"))));
        return;
    }
    if (state_ == State::Authenticating && id == kAuthenticateResponse
        && error == 0 && response.value("user_id").toInteger() == user_id_) {
        state_ = State::Authenticated;
        token_.clear();
        last_response_.start();
        response_timer_->start(kServerResponseTimeoutMs);
        heartbeat_timer_->start();
        emit authenticated(user_id_);
        if (retry_message_) send_pending_message();
        return;
    }
    // 连接控制响应不改变任何业务在途状态、消息列表或查询游标。
    if (is_authenticated() && id == kHeartbeatResponse && error == 0) {
        return;
    }
    if (is_authenticated() && pending_status_peer_ && id == kQueryOnlineResponse && error == 0) {
        if (response.value("peer_id").toInteger() != *pending_status_peer_
            || (!response.value("online").isBool() && !response.value("online").isNull())) {
            fail(tr("ChatServer 返回了不匹配的在线状态。"));
            return;
        }
        finish_peer_status(response.value("online").toBool(), response.value("online").isNull()
            ? tr("在线状态暂不可用，服务端会自动重查，也可手动刷新。") : QString());
        return;
    }
    // 主动状态通知与查询结果复用页面信号，但不能结束在途查询或改动业务状态。
    if (is_authenticated() && id == kPeerPresenceChanged) {
        const auto peer_id = response.value("peer_id").toInteger();
        if (peer_id <= 0 || (!response.value("online").isBool() && !response.value("online").isNull())) {
            fail(tr("ChatServer 返回了非法在线状态通知。"));
            return;
        }
        if (response.value("online").isNull()) {
            emit peer_status_failed(peer_id, tr("在线状态暂不可用，服务端会自动重查，也可手动刷新。"));
        } else {
            emit peer_status_received(peer_id, response.value("online").toBool());
        }
        return;
    }
    if (is_authenticated() && id == kSubmitFriendResponse && error == 0 && pending_friend_peer_
        && response.value("application_id").toInteger() > 0
        && response.value("peer_id").toInteger() == *pending_friend_peer_
        && response.value("status").isString()) {
        const auto peer = *pending_friend_peer_;
        pending_friend_peer_.reset();
        emit friend_request_submitted(peer, response.value("application_id").toInteger(),
                                      response.value("status").toString());
        return;
    }
    if (is_authenticated() && pending_friend_decision_ && id == kDecideFriendResponse && error == 0) {
        const auto application = parse_friend_application(response.value("application").toObject());
        if (!application || application->id != pending_friend_decision_->application_id
            || application->status != (pending_friend_decision_->accept ? "accepted" : "rejected")) {
            fail(tr("ChatServer 返回了不匹配的申请处理结果。"));
            return;
        }
        pending_friend_decision_.reset();
        emit friend_application_received(*application);
        emit friend_decision_finished(application->status == "accepted"
            ? tr("已同意，好友关系已保存。") : tr("已拒绝该申请。"));
        if (application->status == "accepted") sync_friend_list();
        return;
    }
    if (is_authenticated() && (id == kFriendNotification || id == kFriendDecisionNotification)) {
        const auto application = parse_friend_application(response);
        if (!application || (id == kFriendDecisionNotification && application->status == "pending")) {
            fail(tr("ChatServer 返回了非法好友通知。"));
            return;
        }
        emit friend_application_received(*application);
        if (id == kFriendDecisionNotification && application->status == "accepted") sync_friend_list();
        return;
    }
    if (is_authenticated() && friend_list_syncing_ && id == kReadFriendsResponse && error == 0) {
        handle_friend_list_page(response);
        return;
    }
    if (is_authenticated() && friend_syncing_ && id == kReadFriendResponse && error == 0) {
        handle_friend_page(response);
        return;
    }
    // 保存确认只补齐当前消息 ID；不把“已保存”升级为“已送达”。
    if (is_authenticated() && id == kSendMessageResponse && error == 0
        && pending_message_ && response.value("message_id").toInteger() > 0) {
        auto message = *pending_message_;
        message.id = response.value("message_id").toInteger();
        pending_message_.reset();
        retry_message_.reset();
        const bool removed = save_pending_send();
        pending_request_id_.clear();
        emit message_saved(message);
        if (removed) {
            load_pending_send();
            if (retry_message_) send_pending_message();
        } else {
            emit message_rejected(tr("消息已保存，但本地待确认记录清理失败；重新登录会再次核对。"));
        }
        return;
    }
    // 双方都可能收到推送；仅按当前身份判断方向，不触碰 pending_message_。
    if (is_authenticated() && id == kMessageNotification) {
        const auto sender = response.value("sender_id").toInteger();
        const auto recipient = response.value("recipient_id").toInteger();
        if (response.value("message_id").toInteger() <= 0 || sender <= 0 || recipient <= 0
            || (sender != user_id_ && recipient != user_id_)
            || !response.value("text").isString()) {
            fail(tr("ChatServer 返回了非法消息同步通知。"));
            return;
        }
        const ChatMessage message{
            response.value("message_id").toInteger(), sender, recipient,
            response.value("text").toString(), sender == user_id_
                ? ChatMessage::Status::Saved : ChatMessage::Status::Received};
        emit message_synced(message);
        return;
    }
    if (is_authenticated() && inbox_syncing_ && id == kReadMessagesResponse && error == 0) {
        handle_inbox_page(response);
        return;
    }
    if (is_authenticated() && conversations_syncing_ && id == kReadConversationsResponse && error == 0) {
        handle_conversations_page(response);
        return;
    }
    if (is_authenticated() && pending_history_ && id == kReadHistoryResponse && error == 0) {
        handle_history_page(response);
        return;
    }
    if (state_ == State::Authenticated && id == kEchoResponse
        && error == 0 && response.value("text").isString()) {
        emit echo_received(response.value("text").toString());
        return;
    }
    if (is_authenticated() && pending_user_search_ && id == kSearchUserResponse && error == 0) {
        const bool found = response.value("found").toBool();
        const auto user = response.value("user").toObject();
        const auto peer = user.value("user_id").toInteger();
        const auto username = user.value("username").toString();
        if (!response.value("found").isBool()
            || (!found && !response.value("user").isNull())
            || (found && (peer <= 0 || username.isEmpty()
                || (pending_user_search_->type == "id" && peer != pending_user_search_->query.toLongLong())
                || (pending_user_search_->type == "username" && username != pending_user_search_->query)))) {
            fail(tr("ChatServer 返回了不匹配的用户搜索结果。"));
            return;
        }
        pending_user_search_.reset();
        emit user_search_finished(found, peer, username);
        return;
    }
    fail(tr("ChatServer 响应与当前登录阶段不符。"));
}

// 最后消息只是一条已保存记录；不推导完整历史、未读数或其他查询的进度。
void ChatConnection::handle_conversations_page(const QJsonObject& response)
{
    // 第 1 步：完整校验一页，最后消息 ID 必须相对本请求游标严格递减。
    if (!response.value("conversations").isArray() || !response.value("has_more").isBool()) {
        fail(tr("ChatServer 返回了非法最近会话页。"));
        return;
    }
    QVector<ChatConversation> conversations;
    auto last_id = conversations_cursor_;
    for (const auto& value : response.value("conversations").toArray()) {
        const auto row = value.toObject();
        const auto peer = row.value("peer_id").toInteger();
        const auto message = row.value("last_message").toObject();
        const auto id = message.value("message_id").toInteger();
        const auto sender = message.value("sender_id").toInteger();
        if (peer <= 0 || row.value("username").toString().isEmpty()
            || id <= 0 || (last_id != 0 && id >= last_id)
            || (sender != user_id_ && sender != peer) || !message.value("text").isString()) {
            fail(tr("ChatServer 最近会话字段或顺序不符合协议。"));
            return;
        }
        const bool own = sender == user_id_;
        conversations.push_back({peer, row.value("username").toString(),
            {id, sender, own ? peer : user_id_, message.value("text").toString(),
             own ? ChatMessage::Status::Saved : ChatMessage::Status::Received}});
        last_id = id;
    }
    const bool more = response.value("has_more").toBool();
    if (response.value("next_before_message_id").toInteger(-1) != last_id
        || (more && conversations.isEmpty())) {
        fail(tr("ChatServer 最近会话游标没有正确推进。"));
        return;
    }

    // 第 2 步：先发布有效页面，再按 has_more 续读；失败重试由下一次从 0 刷新完成。
    emit conversations_page_received(conversations);
    conversations_cursor_ = last_id;
    if (more) request_conversations_page();
    else {
        conversations_syncing_ = false;
        emit conversations_sync_finished();
    }
}

// 页面先转换为独立消息数据；不把数据库读取解释为送达确认或已读状态。
void ChatConnection::handle_inbox_page(const QJsonObject& response)
{
    // 第 1 步：核对页面结构和升序 ID，避免非法游标导致跳页或无限补读。
    if (!response.value("messages").isArray() || !response.value("has_more").isBool()) {
        fail(tr("ChatServer 返回了非法收件消息页。"));
        return;
    }
    QVector<ChatMessage> messages;
    auto last_id = inbox_cursor_;
    for (const auto& value : response.value("messages").toArray()) {
        const auto row = value.toObject();
        const auto id = row.value("message_id").toInteger();
        const auto sender = row.value("sender_id").toInteger();
        if (id <= last_id || sender <= 0 || !row.value("text").isString()) {
            fail(tr("ChatServer 收件消息字段或顺序不符合协议。"));
            return;
        }
        messages.push_back(ChatMessage{id, sender, user_id_, row.value("text").toString(),
                                       ChatMessage::Status::Received});
        last_id = id;
    }
    const bool has_more = response.value("has_more").toBool();
    if (response.value("next_message_id").toInteger(-1) != last_id
        || (has_more && messages.isEmpty())) {
        fail(tr("ChatServer 收件消息游标没有正确推进。"));
        return;
    }

    // 第 2 步：合并本页后提交游标；实时 2023 只发自己的信号，不修改此状态。
    emit inbox_page_received(messages);
    inbox_cursor_ = last_id;
    if (has_more) {
        request_inbox_page();
    } else {
        inbox_syncing_ = false;
        emit inbox_sync_finished();
    }
}

// 校验整页之后才发布，避免半页错误让界面错误提交历史游标。
void ChatConnection::handle_history_page(const QJsonObject& response)
{
    const auto request = *pending_history_;
    if (response.value("peer_id").toInteger() != request.peer_id
        || !response.value("messages").isArray() || !response.value("has_more").isBool()) {
        fail(tr("ChatServer 返回了不匹配的历史消息页。"));
        return;
    }

    // 第 1 步：首次不设 ID 上界，后续必须严格递减，且发送方只能是自己或对方。
    QVector<ChatMessage> messages;
    auto last_id = request.before_message_id;
    for (const auto& value : response.value("messages").toArray()) {
        const auto row = value.toObject();
        const auto id = row.value("message_id").toInteger();
        const auto sender = row.value("sender_id").toInteger();
        if (id <= 0 || (last_id != 0 && id >= last_id)
            || (sender != user_id_ && sender != request.peer_id)
            || !row.value("text").isString()) {
            fail(tr("ChatServer 历史消息字段或顺序不符合协议。"));
            return;
        }
        const bool own = sender == user_id_;
        messages.push_back(ChatMessage{id, sender, own ? request.peer_id : user_id_,
            row.value("text").toString(),
            own ? ChatMessage::Status::Saved : ChatMessage::Status::Received});
        last_id = id;
    }
    const bool has_more = response.value("has_more").toBool();
    if (response.value("next_before_message_id").toInteger(-1) != last_id
        || (has_more && messages.isEmpty())) {
        fail(tr("ChatServer 历史消息游标没有正确推进。"));
        return;
    }

    // 第 2 步：先结束在途状态；页面按 peer 合并、提交游标，下一页由用户主动加载。
    pending_history_.reset();
    emit history_page_received(request.peer_id, messages, last_id, has_more);
}

// 推送和查询都有完整记录；只接受实际支持的状态，正文保持普通文本。
std::optional<FriendApplication> ChatConnection::parse_friend_application(const QJsonObject& row) const
{
    const auto status = row.value("status").toString();
    const auto requester = row.value("requester_id").toInteger();
    const auto recipient = row.value("recipient_id").toInteger();
    if (row.value("application_id").toInteger() <= 0 || requester <= 0 || recipient <= 0
        || requester == recipient || (requester != user_id_ && recipient != user_id_)
        || !row.value("username").isString() || !row.value("greeting").isString()
        || !row.value("created_at").isString()
        || (status != "pending" && status != "accepted" && status != "rejected")) return std::nullopt;
    return FriendApplication{
        row.value("application_id").toInteger(), row.value("requester_id").toInteger(),
        row.value("username").toString(), row.value("greeting").toString(),
        status, row.value("created_at").toString(), recipient};
}

// 先校验整页，再发布统一记录信号；查询进度独立于先到达的实时推送。
void ChatConnection::handle_friend_page(const QJsonObject& response)
{
    if (!response.value("applications").isArray() || !response.value("has_more").isBool()) {
        fail(tr("ChatServer 返回了非法好友通知页。"));
        return;
    }
    QVector<FriendApplication> applications;
    auto last = friend_cursor_;
    for (const auto& value : response.value("applications").toArray()) {
        const auto application = parse_friend_application(value.toObject());
        if (!application || application->id <= last) {
            fail(tr("ChatServer 好友通知字段或顺序错误。"));
            return;
        }
        applications.push_back(*application);
        last = application->id;
    }
    const bool more = response.value("has_more").toBool();
    if (response.value("next_application_id").toInteger(-1) != last || (more && applications.isEmpty())) {
        fail(tr("ChatServer 好友通知游标没有正确推进。"));
        return;
    }
    for (const auto& application : applications) emit friend_application_received(application);
    friend_cursor_ = last;
    if (more) request_friend_page();
    else {
        friend_syncing_ = false;
        emit friend_sync_finished();
    }
}

// 逐页累积临时数据；成功收齐才替换界面，业务失败不暴露半份好友列表。
void ChatConnection::handle_friend_list_page(const QJsonObject& response)
{
    // 第 1 步：验证整页和单调游标，再追加到本轮临时列表。
    if (!response.value("friends").isArray() || !response.value("has_more").isBool()) {
        fail(tr("ChatServer 返回了非法好友列表页。"));
        return;
    }
    QVector<FriendContact> friends;
    auto last = friend_list_cursor_;
    for (const auto& value : response.value("friends").toArray()) {
        const auto row = value.toObject();
        const auto peer = row.value("peer_id").toInteger();
        if (peer <= last || peer == user_id_ || !row.value("username").isString()
            || !row.value("created_at").isString()) {
            fail(tr("ChatServer 好友列表字段或顺序错误。"));
            return;
        }
        friends.push_back({peer, row.value("username").toString(), row.value("created_at").toString()});
        last = peer;
    }
    const bool more = response.value("has_more").toBool();
    if (response.value("next_peer_id").toInteger(-1) != last || (more && friends.isEmpty())) {
        fail(tr("ChatServer 好友列表游标没有正确推进。"));
        return;
    }
    pending_friends_ += friends;
    friend_list_cursor_ = last;

    // 第 2 步：先收完旧链，再从 0 重查，避免旧响应和新查询共用同一请求类型。
    if (more) {
        request_friend_list_page();
    } else if (friend_list_refresh_pending_) {
        friend_list_refresh_pending_ = false;
        friend_list_cursor_ = 0;
        pending_friends_.clear();
        request_friend_list_page();
    } else {
        friend_list_syncing_ = false;
        emit friend_list_received(pending_friends_);
        pending_friends_.clear();
    }
}

// write 把整帧交给 Qt 的发送缓冲区；不保存指向局部 QByteArray 的裸指针。
bool ChatConnection::send_frame(quint16 id, const QJsonObject& body)
{
    const auto payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    if (payload.isEmpty() || payload.size() > kMaxBodyLength) {
        if (id == kSendMessageRequest) {
            pending_message_.reset();
            retry_message_.reset(); save_pending_send(); pending_request_id_.clear();
            emit message_rejected(tr("消息编码后超过 1024 字节，请缩短正文。"));
        } else {
            fail(tr("消息正文超出 ILV 长度范围。"));
        }
        return false;
    }
    QByteArray frame(kHeaderSize, '\0');
    qToBigEndian(id, frame.data());
    qToBigEndian(static_cast<quint16>(payload.size()), frame.data() + 2);
    frame.append(payload);
    if (socket_->write(frame) == -1) {
        fail(tr("无法发送 ChatServer 请求。"));
        return false;
    }
    return true;
}

// abort 可能同步发出 disconnected，因此先标记并清除身份。
void ChatConnection::reset()
{
    heartbeat_timer_->stop();
    response_timer_->stop();
    last_response_.invalidate();
    state_ = State::Disconnected;
    user_id_ = 0;
    token_.clear();
    receive_buffer_.clear();
    pending_message_.reset();
    inbox_cursor_ = 0;
    inbox_syncing_ = false;
    conversations_cursor_ = 0;
    conversations_syncing_ = false;
    pending_history_.reset();
    friend_cursor_ = 0;
    friend_syncing_ = false;
    friend_list_cursor_ = 0;
    friend_list_syncing_ = false;
    friend_list_refresh_pending_ = false;
    pending_friends_.clear();
    pending_friend_peer_.reset();
    pending_status_peer_.reset();
    queued_status_peer_.reset();
    pending_friend_decision_.reset();
    pending_user_search_.reset();
    socket_->abort();
}

// 主动 reset 后的取消事件不应覆盖原先的失败原因。
void ChatConnection::fail(const QString& message)
{
    if (state_ == State::Disconnected) {
        return;
    }
    reset();
    emit failed(message);
}
