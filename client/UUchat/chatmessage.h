#ifndef CHATMESSAGE_H
#define CHATMESSAGE_H

#include <QString>

// 客户端拥有的消息数据，与列表项和 socket 分离；只表达当前已实现的两种状态。
struct ChatMessage
{
    enum class Status { Saved, Received };

    qint64 id = 0;
    qint64 sender_id = 0;
    qint64 recipient_id = 0;
    QString text;
    Status status = Status::Saved;
};

#endif // CHATMESSAGE_H
