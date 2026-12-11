#include "localchatstore.h"

#include <QCoreApplication>
#include <QDir>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <QVariant>

// 唯一名称允许同一进程的不同窗口拥有独立连接。
LocalChatStore::LocalChatStore()
    : connection_name_("chat-cache-" + QUuid::createUuid().toString(QUuid::WithoutBraces)) {}

// Page 销毁时释放 SQLite 句柄，不留下 Qt 注册表中的失效连接。
LocalChatStore::~LocalChatStore()
{
    close();
}

// 不能在仍有 QSqlQuery 或数据库副本借用连接时移除；本类没有长期查询对象。
void LocalChatStore::close()
{
    if (!database_.isValid()) return;
    database_.close();
    database_ = QSqlDatabase();
    QSqlDatabase::removeDatabase(connection_name_);
}

// 文件与账号一一对应；缓存只保存公开消息和首次观察时间。
bool LocalChatStore::open_for_user(qint64 user_id)
{
    close();
    user_id_ = user_id;
    error_.clear();
    const QDir directory(QCoreApplication::applicationDirPath() + "/chat-cache");
    path_ = directory.filePath(QString("user-%1.sqlite").arg(user_id));
    if (!directory.mkpath(".")) {
        error_ = QStringLiteral("无法创建本地聊天缓存目录");
        return false;
    }
    database_ = QSqlDatabase::addDatabase("QSQLITE", connection_name_);
    database_.setDatabaseName(path_);
    database_.setConnectOptions("QSQLITE_BUSY_TIMEOUT=1000");
    if (!database_.open()) {
        error_ = database_.lastError().text();
        return false;
    }
    QSqlQuery query(database_);
    if (!query.exec(
            "CREATE TABLE IF NOT EXISTS messages ("
            "message_id INTEGER PRIMARY KEY, sender_id INTEGER NOT NULL, "
            "recipient_id INTEGER NOT NULL, text TEXT NOT NULL, observed_at TEXT NOT NULL)")) {
        error_ = query.lastError().text();
        database_.close();
        return false;
    }
    return true;
}

// 整页成功或整页回滚；网络补读游标不在这里持久化，失败仍可重新获取记录。
bool LocalChatStore::save_messages(const QVector<ChatMessage>& messages, const QString& observed_at)
{
    if (!database_.isOpen()) return false;
    error_.clear();
    if (messages.isEmpty()) return true;
    if (!database_.transaction()) {
        error_ = database_.lastError().text();
        return false;
    }
    QSqlQuery query(database_);
    bool saved = query.prepare(
        "INSERT INTO messages(message_id,sender_id,recipient_id,text,observed_at) "
        "VALUES(?,?,?,?,?) ON CONFLICT(message_id) DO NOTHING");
    // 只接受属于当前认证账号且已有服务端 ID 的消息，防止调用点把未确认消息写成历史。
    for (const auto& message : messages) {
        if (!saved) break;
        if (message.id <= 0 || (message.sender_id != user_id_ && message.recipient_id != user_id_)) {
            error_ = QStringLiteral("消息不属于当前账号或尚无服务端 ID");
            saved = false;
            break;
        }
        query.bindValue(0, message.id); query.bindValue(1, message.sender_id);
        query.bindValue(2, message.recipient_id); query.bindValue(3, message.text);
        query.bindValue(4, observed_at);
        saved = query.exec();
    }
    if (!saved) {
        if (error_.isEmpty()) error_ = query.lastError().text();
        database_.rollback();
        return false;
    }
    if (!database_.commit()) {
        error_ = database_.lastError().text();
        database_.rollback();
        return false;
    }
    return true;
}

// 状态由双方 ID 与当前账号推导；SQLite 字符串复制到返回对象。
QVector<CachedMessage> LocalChatStore::load_messages()
{
    if (!database_.isOpen()) return {};
    error_.clear();
    QSqlQuery query(database_);
    if (!query.exec("SELECT message_id,sender_id,recipient_id,text,observed_at "
                    "FROM messages ORDER BY message_id ASC")) {
        error_ = query.lastError().text();
        return {};
    }
    QVector<CachedMessage> messages;
    while (query.next()) {
        const auto sender = query.value(1).toLongLong();
        messages.push_back({
            {query.value(0).toLongLong(), sender, query.value(2).toLongLong(),
             query.value(3).toString(), sender == user_id_
                 ? ChatMessage::Status::Saved : ChatMessage::Status::Received},
            query.value(4).toString()});
    }
    if (query.lastError().isValid()) {
        error_ = query.lastError().text();
        return {};
    }
    return messages;
}

// 不把 SQL 错误伪装成空缓存，调用方需在加载后检查。
QString LocalChatStore::error() const
{
    return error_;
}

// 返回实际账号文件位置，不包含连接凭据。
QString LocalChatStore::path() const
{
    return path_;
}
