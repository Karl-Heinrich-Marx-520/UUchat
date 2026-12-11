#pragma once

#include <QString>

// 服务端确认的好友资料；本地备注独立保存，不覆盖 username 或关系时间。
struct FriendContact {
    qint64 peer_id;
    QString username;
    QString created_at;
};
