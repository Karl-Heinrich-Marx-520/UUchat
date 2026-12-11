#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>

class ChatConnection;
class ChatPage;
class QCloseEvent;
class ContactsPage;
class GroupsPage;
class SettingsPage;

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindow;
}
QT_END_NAMESPACE

class MainWindow final : public QMainWindow
{
    Q_OBJECT

public:
    // 借用登录窗口的连接，页面由本窗口拥有；本窗口只编排布局与退出。
    explicit MainWindow(ChatConnection* connection, QWidget *parent = nullptr);
    // 释放 Designer 界面包装，子控件由 QObject 父子关系释放。
    ~MainWindow() override;

    // 认证成功后开始新的界面会话，再显示独立的主窗口。
    void show_for_user(qint64 user_id);

signals:
    void logout_requested();
    // 后续业务接入在此集中连接，页面不定义尚未存在的 TCP 编号。
    void user_search_requested(const QString& keyword);
    void friend_request_requested(qint64 peer_id, const QString& greeting);
    void create_group_requested(const QString& name, const QList<qint64>& members);
    void open_group_requested(qint64 group_id);
    void history_requested(qint64 peer_id);
    void attachment_requested(qint64 peer_id, const QString& path, bool image);

protected:
    // 关闭聊天窗口等同返回登录，由登录窗口统一断开 TCP。
    void closeEvent(QCloseEvent* event) override;

private:
    Ui::MainWindow *ui;
    ChatPage* chat_page_;
    ContactsPage* contacts_page_;
    GroupsPage* groups_page_;
    SettingsPage* settings_page_;
};
#endif // MAINWINDOW_H
