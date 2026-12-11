#include "logindialog.h"
#include "ui_logindialog.h"

#include "registerdialog.h"
#include "chatconnection.h"
#include "httpmgr.h"
#include "mainwindow.h"
#include "desktopui.h"

#include <QMessageBox>
#include <QRegularExpression>

// 登录窗口编排 HTTP 到 TCP 的连接流程，不直接解析 ILV 字节。
LoginDialog::LoginDialog(QWidget *parent)
    : QDialog(parent)
    , ui(new Ui::LoginDialog)
    , chat_(new ChatConnection(this))
    , main_window_(new MainWindow(chat_, this))
{
    ui->setupUi(this);
    setStyleSheet(desktop::stylesheet());
    resize(400, 510);
    ui->labelQr->setPixmap(desktop::avatar(0, "U", 88));
    ui->labelQr->setMinimumSize(88, 88);
    ui->labelQr->setMaximumSize(88, 88);
    ui->labelLogo->setText(tr("UUchat"));
    ui->labelLogo->setStyleSheet("font-size: 29px; font-weight: 600; color: #0099ff;");
    ui->btnLogin->setMinimumWidth(240);
    ui->btnRegister->setText(tr("注册新账号"));
    setWindowIcon(QIcon(QStringLiteral(":/res/icons/icon.ico")));
    connect(&Httpmgr::GetInstance(), &Httpmgr::sig_login_mod_finish,
            this, &LoginDialog::slot_login_mod_finish);
    connect(chat_, &ChatConnection::authenticating, this, [this] {
        ui->labelStatus->setText(tr("TCP 已连接，正在认证用户身份…"));
    });
    connect(chat_, &ChatConnection::authenticated, this, [this](qint64 user_id) {
        set_busy(false);
        ui->labelStatus->setText(tr("已认证，用户 ID：%1。").arg(user_id));
        main_window_->show_for_user(user_id);
        hide();
        // 窗口初始化并恢复缓存后再查最近会话与收件；两者不共用游标。
        chat_->sync_conversations();
        chat_->sync_inbox();
        chat_->sync_friend_requests();
        chat_->sync_friend_list();
    });
    connect(chat_, &ChatConnection::failed, this, [this](const QString& message) {
        set_busy(false);
        ui->labelStatus->setText(message);
    });
    connect(chat_, &ChatConnection::disconnected, this, [this] {
        set_busy(false);
        ui->labelStatus->setText(tr("ChatServer 已断开，可以重新登录。"));
    });
    connect(main_window_, &MainWindow::logout_requested, this, [this] {
        chat_->disconnect_from_server();
        main_window_->hide();
        show();
    });
}

// 先销毁借用连接的聊天窗口，再由 QObject 回收 ChatConnection。
LoginDialog::~LoginDialog()
{
    delete main_window_;
    delete ui;
}

// 一个按钮在空闲时登录，在已认证时主动断开。
void LoginDialog::on_btnLogin_clicked()
{
    if (chat_->is_authenticated()) {
        chat_->disconnect_from_server();
        return;
    }
    const QString user = ui->lineEditUser->text().trimmed();
    const QString pass = ui->lineEditPassword->text();
    const QRegularExpression username_rule(QStringLiteral("^[A-Za-z0-9_]{3,32}$"));
    if (!username_rule.match(user).hasMatch()
        || pass.toUtf8().size() < 8 || pass.toUtf8().size() > 128) {
        ui->labelStatus->setText(tr("账号需为 3–32 位字母、数字或下划线，密码为 8–128 个 UTF-8 字节。"));
        return;
    }
    set_busy(true);
    ui->labelStatus->setText(tr("正在通过 HTTP 登录…"));
    Httpmgr::GetInstance().PostHttpReq("/login",
        QJsonObject{{"username", user}, {"password", pass}},
        ReqId::ID_LOGIN_USER, Modules::LOGINMOD);
}

// 注册和登录互斥显示，沿用原先的注册窗口生命周期。
void LoginDialog::on_btnRegister_clicked()
{
    if (!m_registerDialog) {
        m_registerDialog = new RegisterDialog(this);
        // 注册界面点“取消”或直接关闭时，隐藏注册窗口并回到登录窗口
        connect(m_registerDialog, &RegisterDialog::backToLogin, this, [this]() {
            m_registerDialog->hide();
            this->show();
        });
    }
    this->hide();
    m_registerDialog->show();
}

// 忘记密码不属于本单元，继续显示原有占位提示。
void LoginDialog::on_labelForget_linkActivated(const QString &link)
{
    QMessageBox::information(this, tr("提示"), tr("忘记密码逻辑待接入..."));

}

// HTTP 成功仅提供凭据，不提前把界面标记为已认证。
void LoginDialog::slot_login_mod_finish(ReqId id, QString res, ErrorCodes err)
{
    if (id != ReqId::ID_LOGIN_USER) {
        return;
    }
    if (err != ErrorCodes::SUCCESS) {
        set_busy(false);
        ui->labelStatus->setText(tr("HTTP 登录失败，请检查 GateServer 地址和运行状态。"));
        return;
    }
    const auto document = QJsonDocument::fromJson(res.toUtf8());
    if (!document.isObject()) {
        set_busy(false);
        ui->labelStatus->setText(tr("登录响应不是有效 JSON 对象。"));
        return;
    }
    const auto response = document.object();
    const int error = response.value("error").toInt(-1);
    if (error != 0) {
        set_busy(false);
        ui->labelStatus->setText(error == 1010 ? tr("账号或密码错误。")
            : tr("登录失败：%1").arg(response.value("msg").toString(tr("响应格式错误"))));
        return;
    }
    const auto user_id = response.value("user_id").toInteger();
    const auto token = response.value("token").toString();
    if (user_id <= 0 || token.isEmpty()) {
        set_busy(false);
        ui->labelStatus->setText(tr("登录响应缺少有效的用户 ID 或 Token。"));
        return;
    }

    QString chat_host;
    quint16 chat_port = 0;
    if (response.contains("chat_server")) {
        const auto route = response.value("chat_server");
        const auto port = route.isObject() ? route.toObject().value("port") : QJsonValue{};
        const auto host = route.isObject() ? route.toObject().value("host") : QJsonValue{};
        const auto numeric_port = port.toInteger(-1);
        if (!host.isString() || host.toString().isEmpty() || !port.isDouble()
            || numeric_port <= 0 || numeric_port > 65535) {
            set_busy(false);
            ui->labelStatus->setText(tr("登录响应中的 ChatServer 地址无效。"));
            return;
        }
        chat_host = host.toString();
        chat_port = static_cast<quint16>(numeric_port);
    }

    // 后续由 socket 的 connected 和认证响应分别推进；密码不继续保留在表单。
    ui->lineEditPassword->clear();
    ui->labelStatus->setText(tr("HTTP 登录成功，正在连接 ChatServer…"));
    chat_->start(user_id, token, chat_host, chat_port);
}

// busy 只表示在等待异步步骤；最终认证状态以 ChatConnection 为准。
void LoginDialog::set_busy(bool busy)
{
    const bool authenticated = chat_->is_authenticated();
    ui->btnLogin->setEnabled(!busy);
    ui->btnLogin->setText(authenticated ? tr("断开连接") : tr("登录"));
    ui->btnRegister->setEnabled(!busy && !authenticated);
    ui->lineEditUser->setEnabled(!busy && !authenticated);
    ui->lineEditPassword->setEnabled(!busy && !authenticated);
}

