#ifndef REGISTERDIALOG_H
#define REGISTERDIALOG_H

#include <QDialog>

#include "httpmgr.h"

QT_BEGIN_NAMESPACE
namespace Ui {
class RegisterDialog;
}
QT_END_NAMESPACE

// 只负责注册表单和 HTTP 结果；邮箱选填，不依赖验证码服务。
class RegisterDialog : public QDialog
{
    Q_OBJECT

public:
    // 建立表单和回包连接；Httpmgr 是进程级对象，QObject 自动管理信号连接。
    explicit RegisterDialog(QWidget *parent = nullptr);
    // 释放表单；进行中的 HTTP 回包不再调用已销毁的窗口。
    ~RegisterDialog() override;

signals:
    void backToLogin(); // 注册成功、取消或关闭时发出，通知登录界面重新显示

protected:
    // 关闭时通知登录窗口恢复显示。
    void closeEvent(QCloseEvent *event) override;

private slots:
    // 本地检查确认密码后提交注册，等待期间禁用重复提交。
    void on_btnOk_clicked();
    // 返回登录窗口，不发送网络请求。
    void on_btnCancel_clicked();

    // 只接收注册响应；业务错误恢复按钮，成功后提示并返回登录页。
    void slot_reg_mod_finish(ReqId id, QString res, ErrorCodes err);

private:
    Ui::RegisterDialog *ui;
};
#endif // REGISTERDIALOG_H
