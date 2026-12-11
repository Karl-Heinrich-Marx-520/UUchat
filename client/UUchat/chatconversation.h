#pragma once

#include "chatmessage.h"

// 最近会话只携带对方资料与最后消息，不代表该私聊的完整历史或未读状态。
struct ChatConversation {
    qint64 peer_id = 0;
    QString username;
    ChatMessage last_message;
};
