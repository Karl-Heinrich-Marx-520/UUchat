#pragma once

#include "friendapplication.h"
#include "friendcontact.h"

#include <QHash>
#include <QWidget>

class QLineEdit;
class QListWidget;
class QLabel;
class QComboBox;
class QSpinBox;
class QPushButton;
class QStackedWidget;
class QDialog;

// 联系人页区分服务端好友和本地/最近联系；备注只影响当前账号的显示。
class ContactsPage final : public QWidget
{
    Q_OBJECT
public:
    // 列表、搜索和详情面板由页面拥有。
    explicit ContactsPage(QWidget* parent = nullptr);
    // 账号切换时从独立配置分组载入本地备注，不混用不同用户资料。
    void begin_session(qint64 user_id);
    // 新会话进入最近联系列表，但不因此成为服务端好友。
    void discover(qint64 peer_id);
    // 打开服务端用户搜索，不再仅凭输入 ID 创建本地联系人。
    void add_contact();
    // 各搜索入口复用此对话框；在途时保留原查询，避免结果归属混淆。
    void open_user_search(const QString& keyword = {});
    // 网络搜索的进度与结果只更新搜索面板，不改变好友关系。
    void set_user_searching(bool searching, const QString& message);
    void show_user_search_result(bool found, qint64 peer_id, const QString& username);
    // 仅在此面板发出的好友申请尚未完成时更新提示。
    void finish_search_application(const QString& message);
    // 后续服务端资料回包可直接更新，不要求重建页面。
    void upsert_contact(qint64 peer_id, const QString& name);
    // 只接收完整成功的好友查询；不把申请终态当作好友资料。
    void replace_friends(const QVector<FriendContact>& friends);
    void set_friend_list_syncing(bool syncing, const QString& message);
    // 查询与推送统一按申请 ID 更新列表；不把申请人自动加入联系人。
    void upsert_application(const FriendApplication& application);
    // 连接和刷新进度只控制通知操作，断线仍保留本次列表供查看。
    void set_connected(bool connected);
    void set_friend_syncing(bool syncing, const QString& message);
    // 等待处理确认时禁用操作；成功记录仍由统一更新入口合并。
    void set_friend_deciding(bool deciding, const QString& message);

signals:
    void chat_requested(qint64 peer_id);
    void name_changed(qint64 peer_id, const QString& name);
    void friend_request_requested(qint64 peer_id, const QString& greeting);
    void user_search_requested(const QString& keyword);
    void user_lookup_requested(const QString& type, const QString& query);
    void refresh_friends_requested();
    void refresh_friend_list_requested();
    void friend_decision_requested(qint64 application_id, bool accept);

private:
    // 根据当前列表项更新右侧资料与动作目标。
    void select_contact();
    // 仅将主动保存的备注写入当前账号配置。
    void save_contact(qint64 peer_id, const QString& name);
    // 统一刷新按钮可用性，避免刷新旧页和处理确认相互覆盖。
    void update_friend_actions();
    // 根据连接、在途请求和真实好友关系刷新搜索控件。
    void update_search_actions();
    // 新输入使旧结果失效，防止把申请发给上次搜索的用户。
    void clear_search_result();

    qint64 user_id_ = 0;
    qint64 current_peer_ = 0;
    QHash<qint64, QString> names_;
    QHash<qint64, QString> remarks_;
    QHash<qint64, FriendContact> friends_;
    QListWidget* list_;
    QLineEdit* search_;
    QLabel* portrait_;
    QLabel* name_;
    QLabel* id_;
    QStackedWidget* sections_;
    QListWidget* applications_;
    QLabel* friend_status_;
    QPushButton* friend_refresh_;
    QPushButton* friend_tab_;
    QLabel* friend_list_status_;
    QPushButton* friend_list_refresh_;
    bool connected_ = false;
    bool friend_syncing_ = false;
    bool friend_deciding_ = false;
    bool friend_list_syncing_ = false;
    QDialog* search_dialog_;
    QComboBox* search_type_;
    QLineEdit* search_query_;
    QPushButton* search_submit_;
    QLabel* search_status_;
    QLabel* search_result_;
    QPushButton* search_apply_;
    qint64 search_peer_ = 0;
    bool user_searching_ = false;
    bool search_applying_ = false;
};

// 群页面提供创建和结果注入接口；当前服务端未实现群协议。
class GroupsPage final : public QWidget
{
    Q_OBJECT
public:
    // 群列表和说明页由本对象持有，空列表不填入虚构群组。
    explicit GroupsPage(QWidget* parent = nullptr);
    // 新账号登录时清除旧账号的群信息。
    void begin_session();
    // 收集名称和成员 ID，并发出统一的创建意图。
    void create_group();
    // 群列表回包到达后复用此入口更新。
    void upsert_group(qint64 group_id, const QString& name, int member_count);

signals:
    void create_requested(const QString& name, const QList<qint64>& members);
    void open_requested(qint64 group_id);

private:
    QListWidget* list_;
};

// 设置只负责本地偏好；服务端地址继续使用现有 config.ini。
class SettingsPage final : public QWidget
{
    Q_OBJECT
public:
    // 从独立偏好文件加载，控件变化立即保存并通知聊天页。
    explicit SettingsPage(QWidget* parent = nullptr);
    // 主窗口创建聊天页后主动应用当前偏好。
    void publish_preferences();

signals:
    void preferences_changed(int font_size, bool enter_to_send);
    void logout_requested();

private:
    // 持久化两个已实现的选项，不记录账号密码或 Token。
    void save();
    QComboBox* send_mode_;
    QSpinBox* font_size_;
};
