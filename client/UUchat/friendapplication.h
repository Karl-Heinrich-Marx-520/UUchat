#pragma once

#include <QString>
#include <QtGlobal>

// 连接解析后交给联系人页的独立数据；申请 ID 用于查询和实时通知去重。
struct FriendApplication {
    qint64 id;
    qint64 requester_id;
    QString username; // 服务端按当前身份返回的对方用户名。
    QString greeting;
    QString status;
    QString created_at;
    qint64 recipient_id;
};
