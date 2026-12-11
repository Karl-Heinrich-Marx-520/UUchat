#include "registerdialog.h"
#include "ui_registerdialog.h"
#include "desktopui.h"

#include <QCloseEvent>
#include <QMessageBox>
#include <QRegularExpression>

// 自动连接 UI 槽和注册回包；不再初始化验证码请求或倒计时。
RegisterDialog::RegisterDialog(QWidget *parent)
    : QDialog(parent)
    , ui(new Ui::RegisterDialog)
{
    ui->setupUi(this);
    setStyleSheet(desktop::stylesheet());
    ui->labelLogo->setText(tr("创建 UUchat 账号"));
    ui->labelLogo->setStyleSheet("font-size: 23px; font-weight: 600; color: #0099ff;");
    setWindowIcon(QIcon(QStringLiteral(":/res/icons/icon.ico")));
    setModal(false);
    connect(&Httpmgr::GetInstance(), &Httpmgr::sig_reg_mod_finish, this, &RegisterDialog::slot_reg_mod_finish);
}

// 窗口销毁时 QObject 断开回包连接，表单由本窗口释放。
RegisterDialog::~RegisterDialog()
{
    delete ui;
}

// 确认密码只在本地比较；HTTP 请求只包含账号、密码和可选邮箱。
void RegisterDialog::on_btnOk_clicked()
{
    const QString username = ui->lineEditUser->text().trimmed();
    const QString email = ui->lineEditEmail->text().trimmed();
    const QString password = ui->lineEditPassword->text();
    const QString confirm = ui->lineEditConfirm->text();

    // 第 1 步：与服务端保持相同字段规则，密码不修剪、不截断。
    const QRegularExpression username_rule(QStringLiteral("^[A-Za-z0-9_]{3,32}$"));
    if (!username_rule.match(username).hasMatch()
        || password.toUtf8().size() < 8 || password.toUtf8().size() > 128) {
        QMessageBox::warning(this, tr("提示"),
            tr("账号需为 3–32 位英文字母、数字或下划线；密码需为 8–128 个 UTF-8 字节。"));
        return;
    }
    if (password != confirm) {
        QMessageBox::warning(this, tr("提示"), tr("两次输入的密码不一致！"));
        return;
    }
    // 第 2 步：禁用按钮直到回包；邮箱为空时省略该字段。
    QJsonObject payload{{"username", username}, {"password", password}};
    if (!email.isEmpty()) {
        payload["email"] = email;
    }
    ui->btnOk->setEnabled(false);
    ui->btnOk->setText(tr("注册中..."));
    Httpmgr::GetInstance().PostHttpReq(
        "/register", payload, ReqId::ID_REG_USER, Modules::REGISTERMOD);
}

// 取消只负责页面切换。
void RegisterDialog::on_btnCancel_clicked()
{
    emit backToLogin();
}

// Httpmgr 已保留 HTTP 400/409 的响应体；这里按 JSON error 解释业务结果。
void RegisterDialog::slot_reg_mod_finish(ReqId id, QString res, ErrorCodes err)
{
    if (id != ReqId::ID_REG_USER) {
        return;
    }
    ui->btnOk->setEnabled(true);
    ui->btnOk->setText(tr("确定"));
    if (err != ErrorCodes::SUCCESS) {
        QMessageBox::warning(this, tr("提示"), tr("无法连接服务器，请检查网关是否启动。"));
        return;
    }
    const auto document = QJsonDocument::fromJson(res.toUtf8());
    if (!document.isObject()) {
        QMessageBox::warning(this, tr("提示"), tr("服务器响应格式错误。"));
        return;
    }
    const auto response = document.object();
    const int error = response.value("error").toInt(-1);
    if (error != 0) {
        const QString message = error == 1008 ? tr("该账号已注册，请更换账号。")
            : error == 1002 ? tr("邮箱格式不正确；也可以不填邮箱。")
            : response.value("msg").toString(tr("注册失败。"));
        QMessageBox::warning(this, tr("提示"), message);
        return;
    }

    // 注册没有自动登录；成功后清空密码并回到登录页，由登录按钮单独发起登录。
    ui->lineEditPassword->clear();
    ui->lineEditConfirm->clear();
    QMessageBox::information(this, tr("提示"), tr("注册成功，用户 ID：%1。")
        .arg(response.value("user_id").toVariant().toLongLong()));
    emit backToLogin();
}

// 关闭注册窗口后恢复登录窗口。
void RegisterDialog::closeEvent(QCloseEvent *event)
{
    emit backToLogin();
    QDialog::closeEvent(event);
}
