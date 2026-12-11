#include "mainwindow.h"
#include "ui_mainwindow.h"

#include "chatconnection.h"
#include "chatpage.h"
#include "desktopui.h"
#include "workspacepages.h"

#include <QCloseEvent>
#include <QButtonGroup>
#include <QMessageBox>
#include <QStatusBar>

// 主窗口提供页面容器；以后新增设置等页面时不需要把业务写进聊天页。
MainWindow::MainWindow(ChatConnection* connection, QWidget *parent)
    : QMainWindow(parent, Qt::Window)
    , ui(new Ui::MainWindow)
    , chat_page_(new ChatPage(connection, this))
    , contacts_page_(new ContactsPage(this))
    , groups_page_(new GroupsPage(this))
    , settings_page_(new SettingsPage(this))
{
    ui->setupUi(this);
    setWindowIcon(QIcon(QStringLiteral(":/res/icons/icon.ico")));
    ui->pages->addWidget(chat_page_);
    ui->pages->addWidget(contacts_page_);
    ui->pages->addWidget(groups_page_);
    ui->pages->addWidget(settings_page_);
    // 导航互斥管理当前页面；新增页面时沿用这里的唯一映射。
    auto* navigation = new QButtonGroup(this);
    const QList<QPushButton*> buttons{ui->btnMessages, ui->btnContacts, ui->btnGroups, ui->btnSettings};
    const QList<desktop::Symbol> symbols{desktop::Symbol::Chat, desktop::Symbol::Contacts,
                                        desktop::Symbol::Group, desktop::Symbol::Settings};
    for (int i = 0; i < buttons.size(); ++i) {
        auto* button = buttons[i]; navigation->addButton(button, i);
        button->setIcon(desktop::icon(symbols[i])); button->setIconSize(QSize(24, 24));
        button->setProperty("nav", true);
        button->setCursor(Qt::PointingHandCursor);
    }
    connect(navigation, &QButtonGroup::idClicked, ui->pages, &QStackedWidget::setCurrentIndex);
    ui->btnLogout->setIcon(desktop::icon(desktop::Symbol::Logout));
    connect(chat_page_, &ChatPage::peer_discovered, contacts_page_, &ContactsPage::discover);
    connect(chat_page_, &ChatPage::peer_username_received, contacts_page_, &ContactsPage::upsert_contact);
    connect(contacts_page_, &ContactsPage::name_changed, chat_page_, &ChatPage::set_peer_name);
    connect(contacts_page_, &ContactsPage::chat_requested, this, [this](qint64 peer) {
        ui->btnMessages->click(); chat_page_->open_peer(peer);
    });
    connect(chat_page_, &ChatPage::add_contact_requested, this, [this] {
        ui->btnContacts->click(); contacts_page_->add_contact();
    });
    connect(chat_page_, &ChatPage::create_group_requested, this, [this] {
        ui->btnGroups->click(); groups_page_->create_group();
    });
    connect(settings_page_, &SettingsPage::preferences_changed, chat_page_, &ChatPage::apply_preferences);
    settings_page_->publish_preferences();
    connect(settings_page_, &SettingsPage::logout_requested, this, &MainWindow::logout_requested);
    // 接口集中转出；当前未接协议时给出真实提示，不产生伪成功消息。
    connect(chat_page_, &ChatPage::history_requested, this, &MainWindow::history_requested);
    connect(chat_page_, &ChatPage::attachment_requested, this, &MainWindow::attachment_requested);
    connect(chat_page_, &ChatPage::user_search_requested, this, &MainWindow::user_search_requested);
    connect(contacts_page_, &ContactsPage::user_search_requested, this, &MainWindow::user_search_requested);
    connect(contacts_page_, &ContactsPage::friend_request_requested, this, &MainWindow::friend_request_requested);
    connect(groups_page_, &GroupsPage::create_requested, this, &MainWindow::create_group_requested);
    connect(groups_page_, &GroupsPage::open_requested, this, &MainWindow::open_group_requested);
    connect(this, &MainWindow::user_search_requested, contacts_page_, &ContactsPage::open_user_search);
    connect(contacts_page_, &ContactsPage::user_lookup_requested, this,
            [connection](const QString& type, const QString& query) {
        connection->search_user(type, query);
    });
    connect(connection, &ChatConnection::user_search_started, this, [this] {
        contacts_page_->set_user_searching(true, tr("正在查找用户…"));
    });
    connect(connection, &ChatConnection::user_search_finished,
            contacts_page_, &ContactsPage::show_user_search_result);
    connect(connection, &ChatConnection::user_search_failed, this, [this](const QString& reason) {
        contacts_page_->set_user_searching(false, reason);
    });
    connect(this, &MainWindow::friend_request_requested, this,
            [this, connection](qint64 peer, const QString& greeting) {
        if (connection->submit_friend_request(peer, greeting))
            statusBar()->showMessage(tr("正在提交好友申请…"));
        else
            contacts_page_->finish_search_application(tr("申请未提交，请检查输入或等待上一条申请完成后重试。"));
    });
    connect(connection, &ChatConnection::friend_request_submitted, this,
            [this](qint64 peer, qint64 id, const QString& status) {
        statusBar()->showMessage(tr("好友申请已保存 · 对方 %1 · #%2 · %3").arg(peer).arg(id).arg(status), 7000);
        contacts_page_->finish_search_application(tr("申请已保存 · %1；好友关系以处理结果为准。").arg(status));
    });
    connect(connection, &ChatConnection::friend_request_failed, this, [this](const QString& reason) {
        statusBar()->showMessage(reason, 10000);
        contacts_page_->finish_search_application(reason);
    });
    connect(contacts_page_, &ContactsPage::refresh_friends_requested,
            connection, &ChatConnection::sync_friend_requests);
    connect(contacts_page_, &ContactsPage::refresh_friend_list_requested,
            connection, &ChatConnection::sync_friend_list);
    connect(connection, &ChatConnection::friend_list_sync_started, this, [this] {
        contacts_page_->set_friend_list_syncing(true, tr("正在加载好友列表…"));
    });
    connect(connection, &ChatConnection::friend_list_received,
            contacts_page_, &ContactsPage::replace_friends);
    connect(connection, &ChatConnection::friend_list_sync_failed, this, [this](const QString& reason) {
        contacts_page_->set_friend_list_syncing(false, reason);
    });
    connect(contacts_page_, &ContactsPage::friend_decision_requested,
            connection, &ChatConnection::decide_friend_request);
    connect(connection, &ChatConnection::friend_decision_started, this, [this] {
        contacts_page_->set_friend_deciding(true, tr("正在处理好友申请…"));
    });
    connect(connection, &ChatConnection::friend_decision_finished, this, [this](const QString& message) {
        contacts_page_->set_friend_deciding(false, message);
    });
    connect(connection, &ChatConnection::friend_application_received,
            contacts_page_, &ContactsPage::upsert_application);
    connect(connection, &ChatConnection::friend_sync_started, this, [this] {
        contacts_page_->set_friend_syncing(true, tr("正在查询好友通知…"));
    });
    connect(connection, &ChatConnection::friend_sync_finished, this, [this] {
        contacts_page_->set_friend_syncing(false, tr("好友通知已更新，在线新申请将自动显示。"));
    });
    connect(connection, &ChatConnection::friend_sync_failed, this, [this](const QString& reason) {
        contacts_page_->set_friend_syncing(false, reason);
    });
    connect(this, &MainWindow::create_group_requested, this, [this] {
        statusBar()->showMessage(tr("服务端群聊协议尚未接入，本次没有创建群聊。"), 7000);
    });
    connect(this, &MainWindow::open_group_requested, this, [this] {
        statusBar()->showMessage(tr("群消息收发尚未接入服务端。"), 7000);
    });
    connect(this, &MainWindow::history_requested, chat_page_, &ChatPage::load_history);
    connect(this, &MainWindow::attachment_requested, this, [this] {
        statusBar()->showMessage(tr("已选择附件；文件上传协议尚未接入，附件未发送。"), 7000);
    });
    connect(ui->btnLogout, &QPushButton::clicked, this, &MainWindow::logout_requested);
    connect(connection, &ChatConnection::failed, this, [this](const QString& reason) {
        ui->labelConnection->setText(tr("连接失败"));
        ui->labelConnection->setToolTip(reason);
        chat_page_->set_connected(false);
        contacts_page_->set_connected(false);
    });
    connect(connection, &ChatConnection::disconnected, this, [this] {
        ui->labelConnection->setText(tr("已断开"));
        chat_page_->set_connected(false);
        contacts_page_->set_connected(false);
    });
}

// 控件仍由 QMainWindow 的 QObject 子对象树管理。
MainWindow::~MainWindow()
{
    delete ui;
}

// 先清除旧账号的界面数据，再显示本次认证身份。
void MainWindow::show_for_user(qint64 user_id)
{
    ui->labelAccount->setText(QString::number(user_id));
    ui->labelAccount->setToolTip(tr("我的用户 ID：%1").arg(user_id));
    ui->selfAvatar->setPixmap(desktop::avatar(user_id, tr("我"), 40));
    ui->labelConnection->setText(tr("在线"));
    ui->labelConnection->setToolTip(QString());
    setWindowTitle(tr("UUchat · 用户 %1").arg(user_id));
    chat_page_->begin_session(user_id);
    contacts_page_->begin_session(user_id);
    groups_page_->begin_session();
    // 先完成各页面账号初始化，再恢复缓存，避免联系人初始化清掉恢复时发现的会话。
    chat_page_->restore_local_messages();
    ui->btnMessages->setChecked(true);
    ui->pages->setCurrentWidget(chat_page_);
    show();
}

// 先显示登录窗口再接受关闭，使返回登录和应用整体退出都能正常完成。
void MainWindow::closeEvent(QCloseEvent* event)
{
    emit logout_requested();
    event->accept();
}
