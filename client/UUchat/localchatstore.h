#pragma once

#include "chatmessage.h"

#include <QSqlDatabase>
#include <QString>
#include <QVector>

// 首次缓存时间仅用于本地列表展示，不表示服务端时间、送达或已读。
struct CachedMessage {
    ChatMessage message;
    QString observed_at;
};

// ChatPage 独占本连接，只在 Qt UI 线程同步读写；不同账号使用不同 SQLite 文件。
class LocalChatStore final {
public:
    // 连接名只标识本进程内的数据库连接，不用默认连接干扰其他页面。
    LocalChatStore();
    // 查询对象均为函数局部变量，析构时先关闭连接再从 Qt 注册表移除。
    ~LocalChatStore();
    LocalChatStore(const LocalChatStore&) = delete;
    LocalChatStore& operator=(const LocalChatStore&) = delete;

    // 新登录关闭旧账号文件，再在 executable/chat-cache 下打开当前账号缓存。
    bool open_for_user(qint64 user_id);
    // 一批已确认消息在一个事务中落盘，重复 ID 保留原记录和首次缓存时间。
    bool save_messages(const QVector<ChatMessage>& messages, const QString& observed_at);
    // 按消息 ID 升序返回自有数据；失败不发布半份缓存，错误通过 error() 区分。
    QVector<CachedMessage> load_messages();
    // 最近操作的错误供页面显示提示和诊断，成功操作清除它。
    QString error() const;
    // 页面可在工具提示中展示实际保存位置，账号密码与 Token 不写入该文件。
    QString path() const;

private:
    // 换账号与析构共用收尾，清空句柄后才能调用 removeDatabase。
    void close();
    QString connection_name_;
    QSqlDatabase database_;
    qint64 user_id_ = 0;
    QString path_;
    QString error_;
};
