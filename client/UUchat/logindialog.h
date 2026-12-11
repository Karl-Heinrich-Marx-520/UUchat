#ifndef LOGINDIALOG_H
#define LOGINDIALOG_H

#include <QDialog>
#include "global.h"

QT_BEGIN_NAMESPACE
namespace Ui {
class LoginDialog;
}
QT_END_NAMESPACE

class RegisterDialog;
class ChatConnection;
class MainWindow;

class LoginDialog : public QDialog
{
    Q_OBJECT

public:
    // 初始化登录流程并拥有连接和聊天主窗口，认证后切换显示。
    explicit LoginDialog(QWidget *parent = nullptr);
    // 释放界面；QObject 自动销毁连接对象并断开回调。
    ~LoginDialog() override;

private slots:
    // 已认证时断开；其余空闲状态下发送 HTTP 登录，不阻塞界面线程。
    void on_btnLogin_clicked();
    // 空闲时显示已有注册窗口，注册成功仍回到本页单独登录。
    void on_btnRegister_clicked();

    // 保留尚未接入的忘记密码提示。
    void on_labelForget_linkActivated(const QString &link);

    // HTTP 登录成功才启动 ChatServer 连接，业务失败恢复输入。
    void slot_login_mod_finish(ReqId id, QString res, ErrorCodes err);

private:
    // 挂起请求期间禁用重复操作；认证后保留断开按钮，锁定账号输入。
    void set_busy(bool busy);

    Ui::LoginDialog *ui;
    ChatConnection* chat_;
    MainWindow* main_window_;
    RegisterDialog *m_registerDialog = nullptr; // 懒创建，复用同一个实例，避免反复 new
};
#endif // LOGINDIALOG_H
