#ifndef CHATPAGE_H
#define CHATPAGE_H

#include "chatmessage.h"
#include "localchatstore.h"

#include <QHash>
#include <QVector>
#include <QWidget>

class ChatConnection;
class LlmAssistant;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPlainTextEdit;
class QPushButton;
class MessageView;
class QStackedWidget;
class QToolButton;

// 消息页拥有会话数据和控件；借用登录窗口拥有的连接，不解析协议。
class ChatPage final : public QWidget
{
    Q_OBJECT

public:
    // connection 必须比页面活得久，所有信号与界面状态均在 Qt UI 线程访问。
    explicit ChatPage(ChatConnection* connection, QWidget* parent = nullptr);

    // 新登录清除上一账号内存并打开本账号缓存；初始化联系人后再恢复消息。
    void begin_session(qint64 user_id);
    // 主窗口在账号页面初始化完成后调用，恢复缓存不增加未读数或再次写盘。
    void restore_local_messages();

    // 断线后仍可查看本次内存消息，但禁止继续发送。
    void set_connected(bool connected);

    // 联系人页和后续搜索结果通过此入口打开私聊。
    void open_peer(qint64 peer_id);
    // 备注属于本地账号偏好，不等同于服务端好友关系。
    void set_peer_name(qint64 peer_id, const QString& name);
    // 设置页集中更新消息字号和发送快捷键。
    void apply_preferences(int font_size, bool enter_to_send);
    // 返回本地备注或用户 ID 名称，不把它作为服务器身份信息。
    QString peer_name(qint64 peer_id) const;

    // 主窗口统一接入历史意图；只加载该私聊的一页，允许等待期间切换其他会话。
    void load_history(qint64 peer_id);

signals:
    void peer_discovered(qint64 peer_id);
    // 服务端会话携带的用户名交给联系人页，统一保留本地备注优先级。
    void peer_username_received(qint64 peer_id, const QString& username);
    void add_contact_requested();
    void create_group_requested();
    void user_search_requested(const QString& keyword);
    void history_requested(qint64 peer_id);
    void attachment_requested(qint64 peer_id, const QString& path, bool image);

protected:
    // Enter 与 Ctrl+Enter 的行为由用户设置决定，Shift+Enter 始终换行。
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    // 切换时保存和恢复各自草稿，不改变网络连接和认证身份。
    void select_conversation(QListWidgetItem* item);

    // 一次只提交一条消息，结果返回前保留正文并锁定编辑和会话切换。
    void send_current_message();

    // 按对方用户 ID 和消息 ID 有序合并；返回是否新增，重复消息不增加未读数。
    bool append_message(const ChatMessage& message, bool historical = false,
                        const QString& observed_at = {});
    // 每个网络批次先尝试落盘；失败提示用户，消息仍正常进入本次内存。
    QString cache_messages(const QVector<ChatMessage>& messages);
    // 置顶优先，其余按最新消息 ID 排序；重排时保持当前会话与草稿。
    void sort_conversations();

    // 列表项只保存会话键，消息正文保存在 conversations_ 中。
    QListWidgetItem* ensure_conversation(qint64 peer_id);

    // 从当前会话的数据生成展示，正文始终按普通文本处理。
    void render_conversation(bool preserve_position = false);

    // 只清空本次展示并重置历史游标，缓存保留，重新登录或加载历史可恢复。
    void clear_conversation(qint64 peer_id);

    // 根据连接、会话、在途发送和正文统一控制操作是否可用。
    void update_controls();
    // 按 ID、备注和本次会话正文过滤，不向服务端发送搜索请求。
    void filter_conversations();
    // 会话上下文菜单只管理本地置顶与展示，清空不会删除数据库记录。
    void conversation_menu(const QPoint& position);
    // 新聊天在小对话框中输入用户 ID，主列表保持简洁。
    void new_conversation();
    // 切换或刷新时替换订阅并清旧状态，空目标取消订阅；断线只显示未知。
    void refresh_peer_status();
    // 将当前私聊变成可编辑预览并交给助手，不自动发送模型结果。
    void request_ai_assistance(const QString& task);

    ChatConnection* connection_;
    LlmAssistant* assistant_;
    LocalChatStore local_store_;
    qint64 user_id_ = 0;
    qint64 current_peer_ = 0;
    bool connected_ = false;
    bool sending_ = false;
    // 会话记录拥有消息与草稿，控件只是当前记录的视图。
    struct Conversation {
        QVector<ChatMessage> messages;
        QString draft;
        int unread = 0;
        bool pinned = false;
        QString last_time;
        qint64 history_cursor = 0;
        bool history_loaded = false;
        bool history_has_more = true;
        QString history_error;
    };
    QHash<qint64, Conversation> conversations_;
    QListWidget* conversation_list_;
    QLabel* title_;
    QLabel* peer_status_;
    QToolButton* refresh_status_;
    MessageView* transcript_;
    QPlainTextEdit* composer_;
    QLabel* feedback_;
    QPushButton* send_;
    QPushButton* assistant_button_;
    QLabel* inbox_status_;
    QLabel* cache_status_;
    QPushButton* sync_inbox_;
    bool inbox_syncing_ = false;
    QToolButton* refresh_conversations_;
    QLabel* conversations_status_;
    bool conversations_syncing_ = false;
    QLabel* history_status_;
    QPushButton* load_older_;
    QLineEdit* search_;
    QLineEdit* message_search_;
    QStackedWidget* chat_stack_;
    QHash<qint64, QString> peer_names_;
    int font_size_ = 14;
    bool enter_to_send_ = true;
};

#endif // CHATPAGE_H
