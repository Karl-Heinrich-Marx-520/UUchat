#include "workspacepages.h"
#include "desktopui.h"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QSpinBox>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace {
// 页面统一使用标题和副标题，内容由调用方继续加入布局。
QVBoxLayout* page_layout(QWidget* page, const QString& title, const QString& subtitle)
{
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(32, 28, 32, 26); layout->setSpacing(20);
    auto* heading = new QLabel(title, page); heading->setObjectName("pageTitle");
    layout->addWidget(heading);
    auto* description = new QLabel(subtitle, page);
    description->setObjectName("mutedLabel"); description->setWordWrap(true);
    layout->addWidget(description);
    return layout;
}
}

// 联系人和好友通知分区；真实好友、最近联系与本地备注在同一列表中明确标注。
ContactsPage::ContactsPage(QWidget* parent) : QWidget(parent)
{
    setObjectName("contactsPage");
    auto* layout = page_layout(this, tr("联系人"), tr("好友与最近联系，随时开始对话"));
    auto* tabs = new QHBoxLayout;
    auto* contacts_tab = new QPushButton(tr("联系人"), this);
    contacts_tab->setObjectName("contactsTab");
    friend_tab_ = new QPushButton(tr("好友通知"), this);
    friend_tab_->setObjectName("friendNotificationsTab");
    tabs->addWidget(contacts_tab); tabs->addWidget(friend_tab_); tabs->addStretch();
    layout->addLayout(tabs);
    sections_ = new QStackedWidget(this);
    auto* contacts = new QWidget(sections_);
    auto* contacts_layout = new QVBoxLayout(contacts);
    contacts_layout->setContentsMargins(0, 0, 0, 0);
    auto* actions = new QHBoxLayout;
    search_ = new QLineEdit(this); search_->setObjectName("contactSearch");
    search_->setPlaceholderText(tr("搜索联系人或用户 ID"));
    search_->addAction(desktop::icon(desktop::Symbol::Search), QLineEdit::LeadingPosition);
    auto* add = new QPushButton(tr("+ 添加联系人"), this); add->setObjectName("primaryButton");
    actions->addWidget(search_, 1); actions->addWidget(add); contacts_layout->addLayout(actions);
    auto* friend_header = new QHBoxLayout;
    friend_list_status_ = new QLabel(tr("登录后自动加载好友"), contacts);
    friend_list_status_->setObjectName("friendListStatus");
    friend_list_status_->setWordWrap(true); friend_list_status_->setTextFormat(Qt::PlainText);
    friend_list_refresh_ = new QPushButton(tr("刷新好友"), contacts);
    friend_list_refresh_->setObjectName("refreshFriendList");
    friend_header->addWidget(friend_list_status_, 1); friend_header->addWidget(friend_list_refresh_);
    contacts_layout->addLayout(friend_header);
    auto* panels = new QHBoxLayout;
    list_ = new QListWidget(this); list_->setObjectName("contactList");
    list_->setIconSize(QSize(40, 40)); list_->setMinimumWidth(230);
    panels->addWidget(list_, 1);
    auto* card = new QFrame(this); card->setObjectName("card");
    auto* detail = new QVBoxLayout(card); detail->setContentsMargins(36, 40, 36, 36);
    portrait_ = new QLabel(card); portrait_->setAlignment(Qt::AlignCenter);
    portrait_->setPixmap(desktop::avatar(0, "U", 80));
    name_ = new QLabel(tr("选择一位联系人"), card); name_->setObjectName("sectionTitle");
    name_->setTextFormat(Qt::PlainText); name_->setAlignment(Qt::AlignCenter);
    id_ = new QLabel(tr("本地通讯录不等同于服务器好友关系"), card);
    id_->setTextFormat(Qt::PlainText);
    id_->setObjectName("mutedLabel"); id_->setAlignment(Qt::AlignCenter); id_->setWordWrap(true);
    auto* chat = new QPushButton(tr("发消息"), card); chat->setObjectName("primaryButton");
    auto* remark = new QPushButton(tr("设置本地备注"), card);
    auto* request = new QPushButton(tr("申请添加好友"), card);
    chat->setObjectName("contactChat"); remark->setObjectName("contactRemark");
    request->setObjectName("contactRequest");
    chat->setEnabled(false); remark->setEnabled(false); request->setEnabled(false);
    detail->addStretch(); detail->addWidget(portrait_); detail->addSpacing(14);
    detail->addWidget(name_); detail->addWidget(id_); detail->addSpacing(24);
    detail->addWidget(chat); detail->addWidget(remark); detail->addWidget(request); detail->addStretch();
    panels->addWidget(card, 2); contacts_layout->addLayout(panels, 1);
    sections_->addWidget(contacts);
    auto* notifications = new QWidget(sections_);
    auto* notifications_layout = new QVBoxLayout(notifications);
    notifications_layout->setContentsMargins(0, 0, 0, 0);
    auto* notice_header = new QHBoxLayout;
    friend_status_ = new QLabel(tr("登录后自动查询好友通知"), notifications);
    friend_status_->setObjectName("friendSyncStatus");
    friend_status_->setWordWrap(true); friend_status_->setTextFormat(Qt::PlainText);
    friend_refresh_ = new QPushButton(tr("刷新"), notifications);
    friend_refresh_->setObjectName("refreshFriendNotifications");
    notice_header->addWidget(friend_status_, 1); notice_header->addWidget(friend_refresh_);
    notifications_layout->addLayout(notice_header);
    applications_ = new QListWidget(notifications);
    applications_->setObjectName("friendNotifications");
    applications_->setSpacing(8);
    notifications_layout->addWidget(applications_, 1);
    auto* note = new QLabel(tr("发出和收到的申请均可查看；处理结果实时同步到双方在线窗口，离线后登录可恢复。"), notifications);
    note->setObjectName("mutedLabel"); note->setWordWrap(true);
    notifications_layout->addWidget(note);
    sections_->addWidget(notifications); layout->addWidget(sections_, 1);
    connect(contacts_tab, &QPushButton::clicked, this, [this] { sections_->setCurrentIndex(0); });
    connect(friend_tab_, &QPushButton::clicked, this, [this] { sections_->setCurrentIndex(1); });
    connect(friend_refresh_, &QPushButton::clicked, this, &ContactsPage::refresh_friends_requested);
    connect(friend_list_refresh_, &QPushButton::clicked, this, &ContactsPage::refresh_friend_list_requested);
    connect(add, &QPushButton::clicked, this, &ContactsPage::add_contact);
    connect(list_, &QListWidget::currentRowChanged, this, &ContactsPage::select_contact);
    connect(list_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        if (connected_) emit chat_requested(item->data(Qt::UserRole).toLongLong());
    });
    connect(search_, &QLineEdit::textChanged, this, [this](const QString& text) {
        for (int row = 0; row < list_->count(); ++row) {
            auto* item = list_->item(row);
            item->setHidden(!item->text().contains(text, Qt::CaseInsensitive));
        }
    });
    connect(search_, &QLineEdit::returnPressed, this, [this] { emit user_search_requested(search_->text()); });
    connect(chat, &QPushButton::clicked, this, [this] { if (current_peer_ > 0) emit chat_requested(current_peer_); });
    connect(remark, &QPushButton::clicked, this, [this] {
        if (current_peer_ <= 0) return;
        bool ok = false;
        const auto name = QInputDialog::getText(this, tr("本地备注"), tr("备注名称"),
            QLineEdit::Normal, names_.value(current_peer_), &ok).trimmed();
        if (ok && !name.isEmpty()) save_contact(current_peer_, name);
    });
    connect(request, &QPushButton::clicked, this, [this] {
        if (current_peer_ <= 0) return;
        bool ok = false;
        const auto greeting = QInputDialog::getText(this, tr("好友申请"), tr("验证消息"),
            QLineEdit::Normal, tr("你好，一起聊聊吧"), &ok);
        if (ok) emit friend_request_requested(current_peer_, greeting);
    });

    // 搜索是独立面板；只有收到真实搜索结果后才能发起已有的好友申请业务。
    search_dialog_ = new QDialog(this);
    search_dialog_->setObjectName("userSearchDialog");
    search_dialog_->setWindowTitle(tr("查找用户"));
    search_dialog_->setMinimumWidth(520);
    auto* search_layout = page_layout(search_dialog_, tr("发现新朋友"), tr("按用户 ID 或完整用户名精确查找"));
    auto* search_row = new QHBoxLayout;
    search_type_ = new QComboBox(search_dialog_); search_type_->setObjectName("userSearchType");
    search_type_->addItem(tr("用户名"), "username"); search_type_->addItem(tr("用户 ID"), "id");
    search_query_ = new QLineEdit(search_dialog_); search_query_->setObjectName("userSearchInput");
    search_query_->setMaxLength(32); search_query_->setPlaceholderText(tr("输入完整用户名，区分大小写"));
    search_submit_ = new QPushButton(tr("查找"), search_dialog_); search_submit_->setObjectName("searchUser");
    search_row->addWidget(search_type_); search_row->addWidget(search_query_, 1); search_row->addWidget(search_submit_);
    search_layout->addLayout(search_row);
    search_status_ = new QLabel(tr("选择查找方式后输入内容。"), search_dialog_);
    search_status_->setObjectName("userSearchStatus"); search_status_->setWordWrap(true);
    search_status_->setTextFormat(Qt::PlainText);
    search_result_ = new QLabel(search_dialog_); search_result_->setObjectName("userSearchResult");
    search_result_->setTextFormat(Qt::PlainText); search_result_->setMinimumHeight(85);
    search_result_->setAlignment(Qt::AlignCenter);
    search_apply_ = new QPushButton(tr("申请添加好友"), search_dialog_);
    search_apply_->setObjectName("searchUserApply");
    search_layout->addWidget(search_status_); search_layout->addWidget(search_result_);
    search_layout->addWidget(search_apply_);
    connect(search_query_, &QLineEdit::textChanged, this, &ContactsPage::clear_search_result);
    connect(search_type_, &QComboBox::currentIndexChanged, this, [this] {
        search_query_->setPlaceholderText(search_type_->currentData() == "id"
            ? tr("输入正整数用户 ID") : tr("输入完整用户名，区分大小写"));
        clear_search_result();
    });
    connect(search_submit_, &QPushButton::clicked, this, [this] {
        clear_search_result();
        emit user_lookup_requested(search_type_->currentData().toString(), search_query_->text());
    });
    connect(search_query_, &QLineEdit::returnPressed, search_submit_, &QPushButton::click);
    connect(search_apply_, &QPushButton::clicked, this, [this] {
        const auto peer = search_peer_;
        bool ok = false;
        const auto greeting = QInputDialog::getText(search_dialog_, tr("好友申请"), tr("验证消息"),
            QLineEdit::Normal, tr("你好，一起聊聊吧"), &ok);
        // 输入验证消息期间可能断线或刷新好友关系，确认后再核对目标。
        if (!ok || !connected_ || peer != search_peer_ || friends_.contains(peer)) return;
        search_applying_ = true;
        search_status_->setText(tr("正在提交好友申请…"));
        update_search_actions();
        emit friend_request_requested(peer, greeting);
    });
    update_search_actions();
}

// 仅恢复当前账号主动保存的本地联系人，其余最近联系由会话事件发现。
void ContactsPage::begin_session(qint64 user_id)
{
    user_id_ = user_id; current_peer_ = 0;
    names_.clear(); remarks_.clear(); friends_.clear(); list_->clear(); search_->clear();
    applications_->clear(); friend_tab_->setText(tr("好友通知"));
    sections_->setCurrentIndex(0);
    connected_ = true;
    search_dialog_->hide();
    user_searching_ = false; search_applying_ = false;
    search_query_->clear(); clear_search_result();
    friend_deciding_ = false;
    set_friend_syncing(false, tr("等待自动查询好友通知…"));
    set_friend_list_syncing(false, tr("等待自动加载好友…"));
    QSettings settings(desktop::preferences_path(), QSettings::IniFormat);
    settings.beginGroup(QString("contacts/%1").arg(user_id_));
    for (const auto& key : settings.childKeys()) {
        bool valid = false; const auto id = key.toLongLong(&valid);
        if (valid && id > 0) {
            remarks_[id] = settings.value(key).toString();
            upsert_contact(id, remarks_.value(id));
        }
    }
    select_contact();
}

// 最近联系不写入永久通讯录，避免把接收消息等同于添加好友。
void ContactsPage::discover(qint64 peer_id)
{
    if (!names_.contains(peer_id)) upsert_contact(peer_id, tr("用户 %1").arg(peer_id));
}

// 添加入口先查询真实账号；本地备注仍通过原有“设置本地备注”入口维护。
void ContactsPage::add_contact()
{
    open_user_search();
}

// 对话框由页面持有；关闭只隐藏，仍由当前连接接收在途响应。
void ContactsPage::open_user_search(const QString& keyword)
{
    if (!user_searching_ && !search_applying_) {
        if (!keyword.isEmpty()) search_query_->setText(keyword);
        clear_search_result();
    }
    search_dialog_->show(); search_dialog_->raise(); search_dialog_->activateWindow();
    search_query_->setFocus();
}

// 查找期间锁定条件，返回或业务失败后恢复编辑。
void ContactsPage::set_user_searching(bool searching, const QString& message)
{
    user_searching_ = searching;
    search_status_->setText(message);
    update_search_actions();
}

// 搜索不增加联系人或好友；申请动作只引用本次结果的 ID。
void ContactsPage::show_user_search_result(bool found, qint64 peer_id, const QString& username)
{
    user_searching_ = false;
    search_peer_ = found ? peer_id : 0;
    search_result_->setText(found ? tr("%1\n用户 ID：%2").arg(username).arg(peer_id) : QString());
    search_status_->setText(!found ? tr("没有找到该用户，请检查查找方式和输入。")
        : peer_id == user_id_ ? tr("这是你自己的账号。")
        : friends_.contains(peer_id) ? tr("对方已经是你的好友。") : tr("找到用户，可申请添加好友。"));
    update_search_actions();
}

// 申请结果独立于搜索结果；失败保留目标供重试，成功不伪造好友关系。
void ContactsPage::finish_search_application(const QString& message)
{
    if (!search_applying_) return;
    search_applying_ = false;
    search_status_->setText(message);
    update_search_actions();
}

// 查询条件改变即撤销旧结果，避免旧按钮操作错误对象。
void ContactsPage::clear_search_result()
{
    search_peer_ = 0;
    search_result_->clear();
    search_status_->setText(tr("选择查找方式后输入内容。"));
    update_search_actions();
}

// 连接断开时禁止搜索与申请，在途时禁止改写当前结果的归属。
void ContactsPage::update_search_actions()
{
    const bool editable = connected_ && !user_searching_ && !search_applying_;
    search_type_->setEnabled(editable); search_query_->setEnabled(editable);
    search_submit_->setEnabled(editable && !search_query_->text().isEmpty());
    search_apply_->setEnabled(editable && search_peer_ > 0
        && search_peer_ != user_id_ && !friends_.contains(search_peer_));
}

// 显示名优先取本地备注，再取好友用户名；网络资料不写回本地备注。
void ContactsPage::upsert_contact(qint64 peer_id, const QString& name)
{
    const auto display_name = remarks_.value(peer_id,
        friends_.contains(peer_id) ? friends_.value(peer_id).username : name);
    names_[peer_id] = display_name;
    QListWidgetItem* item = nullptr;
    for (int row = 0; row < list_->count(); ++row) {
        if (list_->item(row)->data(Qt::UserRole).toLongLong() == peer_id) item = list_->item(row);
    }
    if (!item) { item = new QListWidgetItem(list_); item->setData(Qt::UserRole, peer_id); }
    const bool is_friend = friends_.contains(peer_id);
    item->setData(Qt::UserRole + 1, is_friend);
    item->setText(QString("%1\n%2 · ID %3").arg(display_name,
        is_friend ? tr("好友") : tr("本地 / 最近联系")).arg(peer_id));
    item->setIcon(QIcon(desktop::avatar(peer_id, display_name)));
    item->setSizeHint(QSize(220, 68));
    item->setHidden(!item->text().contains(search_->text(), Qt::CaseInsensitive));
    emit name_changed(peer_id, display_name);
    if (current_peer_ == peer_id) select_contact();
}

// 成功收齐后统一更新关系；本地备注和最近联系人继续保留，不因刷新而清空。
void ContactsPage::replace_friends(const QVector<FriendContact>& friends)
{
    friends_.clear();
    for (const auto& contact : friends) friends_.insert(contact.peer_id, contact);
    // 保留已知非好友用户名；真实好友仍按好友资料与本地备注计算显示名。
    const auto known_ids = names_.keys();
    for (const auto peer : known_ids) upsert_contact(peer, names_.value(peer));
    for (const auto& contact : friends) upsert_contact(contact.peer_id, contact.username);
    set_friend_list_syncing(false, tr("已同步 %1 位好友 · 本地/最近联系不等于好友").arg(friends_.size()));
    update_search_actions();
    select_contact();
}

// 与申请通知刷新独立，查询失败时只改提示，不清除现有关系和备注。
void ContactsPage::set_friend_list_syncing(bool syncing, const QString& message)
{
    friend_list_syncing_ = syncing;
    friend_list_status_->setText(message);
    friend_list_refresh_->setEnabled(connected_ && !friend_list_syncing_);
}

// 无选中项时恢复空资料，不保留上一账号的头像与 ID。
void ContactsPage::select_contact()
{
    auto* item = list_->currentItem();
    current_peer_ = item ? item->data(Qt::UserRole).toLongLong() : 0;
    for (const auto* key : {"contactChat", "contactRemark", "contactRequest"})
        findChild<QPushButton*>(key)->setEnabled(current_peer_ > 0);
    findChild<QPushButton*>("contactRequest")->setEnabled(
        connected_ && current_peer_ > 0 && current_peer_ != user_id_ && !friends_.contains(current_peer_));
    name_->setText(current_peer_ ? names_.value(current_peer_) : tr("选择一位联系人"));
    if (friends_.contains(current_peer_)) {
        const auto contact = friends_.value(current_peer_);
        id_->setText(tr("用户 ID：%1 · 好友\n用户名：%2\n建立好友关系：%3")
            .arg(current_peer_).arg(contact.username, contact.created_at));
    } else {
        id_->setText(current_peer_ ? tr("用户 ID：%1 · 本地 / 最近联系").arg(current_peer_)
                                   : tr("选择好友可发消息；本地/最近联系不等于好友"));
    }
    portrait_->setPixmap(desktop::avatar(current_peer_, current_peer_ ? names_.value(current_peer_) : "U", 80));
}

// 配置按用户 ID 分组，保存备注后通过同一更新入口刷新页面。
void ContactsPage::save_contact(qint64 peer_id, const QString& name)
{
    QSettings settings(desktop::preferences_path(), QSettings::IniFormat);
    settings.setValue(QString("contacts/%1/%2").arg(user_id_).arg(peer_id), name);
    remarks_[peer_id] = name;
    upsert_contact(peer_id, name);
}

// 新记录按 ID 降序展示；查询重叠推送只更新同一行，不累加通知或本地联系人。
void ContactsPage::upsert_application(const FriendApplication& application)
{
    QListWidgetItem* item = nullptr;
    int position = 0;
    for (int row = 0; row < applications_->count(); ++row) {
        const auto id = applications_->item(row)->data(Qt::UserRole).toLongLong();
        if (id == application.id) item = applications_->item(row);
        if (id > application.id) ++position;
    }
    if (!item) {
        item = new QListWidgetItem;
        item->setData(Qt::UserRole, application.id);
        applications_->insertItem(position, item);
    } else {
        // 终态不会再退回 pending，忽略晚到的旧查询或新建通知快照。
        if (item->data(Qt::UserRole + 2).toString() != "pending" && application.status == "pending") return;
        // 先让列表解除旧控件登记并延迟回收，不能直接删除仍由视图管理的控件。
        applications_->removeItemWidget(item);
    }
    item->setData(Qt::UserRole + 1, application.requester_id);
    item->setData(Qt::UserRole + 2, application.status);
    const bool outgoing = application.requester_id == user_id_;
    const auto peer_id = outgoing ? application.recipient_id : application.requester_id;
    item->setData(Qt::UserRole + 3, outgoing);
    auto* card = new QFrame(applications_); card->setObjectName("card");
    auto* row = new QHBoxLayout(card); row->setContentsMargins(18, 14, 18, 14);
    auto* avatar = new QLabel(card);
    avatar->setPixmap(desktop::avatar(peer_id, application.username, 42));
    row->addWidget(avatar, 0, Qt::AlignTop);
    auto* text = new QVBoxLayout;
    auto* name = new QLabel(tr("%1 · ID %2 · %3").arg(application.username).arg(peer_id)
        .arg(outgoing ? tr("我发出的申请") : tr("收到的申请")), card);
    name->setTextFormat(Qt::PlainText); name->setObjectName("sectionTitle");
    auto* greeting = new QLabel(application.greeting.isEmpty()
        ? (outgoing ? tr("请求添加对方为好友") : tr("请求添加你为好友")) : application.greeting, card);
    greeting->setTextFormat(Qt::PlainText); greeting->setWordWrap(true);
    auto* time = new QLabel(application.created_at, card); time->setObjectName("mutedLabel");
    text->addWidget(name); text->addWidget(greeting); text->addWidget(time);
    row->addLayout(text, 1);
    auto* state = new QLabel(application.status == "accepted" ? (outgoing ? tr("对方已同意") : tr("已同意"))
        : application.status == "rejected" ? (outgoing ? tr("对方已拒绝") : tr("已拒绝"))
        : (outgoing ? tr("等待对方处理") : tr("等待处理")), card);
    state->setObjectName("mutedLabel"); row->addWidget(state);
    if (!outgoing && application.status == "pending") {
        auto* actions = new QVBoxLayout;
        for (const bool accept : {true, false}) {
            auto* button = new QPushButton(accept ? tr("同意") : tr("拒绝"), card);
            button->setObjectName(accept ? "acceptFriendRequest" : "rejectFriendRequest");
            button->setProperty("friendDecision", true);
            button->setEnabled(connected_ && !friend_syncing_ && !friend_deciding_);
            connect(button, &QPushButton::clicked, this, [this, id = application.id, accept] {
                emit friend_decision_requested(id, accept);
            });
            actions->addWidget(button);
        }
        row->addLayout(actions);
    }
    item->setSizeHint(QSize(560, qMax(120, card->sizeHint().height())));
    applications_->setItemWidget(item, card);
    friend_tab_->setText(tr("好友通知（%1）").arg(applications_->count()));
}

// 断线禁止刷新和提交；已有通知及本地联系人仍可查看。
void ContactsPage::set_connected(bool connected)
{
    connected_ = connected;
    update_friend_actions();
    select_contact();
    friend_list_refresh_->setEnabled(connected_ && !friend_list_syncing_);
    if (!connected) {
        search_dialog_->hide();
        user_searching_ = false; search_applying_ = false;
        clear_search_result();
        search_status_->setText(tr("连接已断开，请重新登录后搜索。"));
        friend_status_->setText(tr("连接已断开，重新登录后自动查询。"));
        friend_list_status_->setText(tr("连接已断开，保留本次联系人供查看。"));
    }
    update_search_actions();
}

// 页面只展示刷新状态，分页游标始终由连接管理。
void ContactsPage::set_friend_syncing(bool syncing, const QString& message)
{
    friend_syncing_ = syncing;
    update_friend_actions();
    friend_status_->setText(message);
}

// 只表示当前请求是否在途，不把按钮点击当成数据库处理结果。
void ContactsPage::set_friend_deciding(bool deciding, const QString& message)
{
    friend_deciding_ = deciding;
    update_friend_actions();
    friend_status_->setText(message);
}

// 查询与处理暂时互斥，正常聊天、实时通知仍独立运行。
void ContactsPage::update_friend_actions()
{
    const bool enabled = connected_ && !friend_syncing_ && !friend_deciding_;
    friend_refresh_->setEnabled(enabled);
    for (int row = 0; row < applications_->count(); ++row) {
        auto* card = applications_->itemWidget(applications_->item(row));
        for (auto* button : card->findChildren<QPushButton*>())
            if (button->property("friendDecision").toBool()) button->setEnabled(enabled);
    }
}

// 群列表与操作入口准备好，但空态清楚表示尚未接入服务器。
GroupsPage::GroupsPage(QWidget* parent) : QWidget(parent)
{
    setObjectName("groupsPage");
    auto* layout = page_layout(this, tr("群聊"), tr("把熟悉的人聚在一起"));
    auto* add = new QPushButton(tr("+ 创建群聊"), this); add->setObjectName("primaryButton");
    layout->addWidget(add, 0, Qt::AlignLeft);
    auto* area = new QWidget(this);
    auto* area_layout = new QVBoxLayout(area);
    list_ = new QListWidget(area); list_->setObjectName("groupList");
    area_layout->addWidget(list_, 1);
    auto* empty = new QLabel(tr("还没有群聊\n\n与更多好友分享同一段故事"), area);
    empty->setObjectName("groupEmpty");
    empty->setAlignment(Qt::AlignCenter);
    empty->setStyleSheet("color: #9ca8ba; font-size: 16px; padding: 45px;");
    area_layout->addWidget(empty, 1);
    layout->addWidget(area, 1);
    auto* note = new QLabel(tr("群聊界面已准备好，创建与收发将在服务端群聊协议接入后启用。"), this);
    note->setObjectName("mutedLabel"); note->setWordWrap(true); layout->addWidget(note);
    connect(add, &QPushButton::clicked, this, &GroupsPage::create_group);
    connect(list_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        emit open_requested(item->data(Qt::UserRole).toLongLong());
    });
}

// 群数据按登录会话隔离，避免换账号仍显示上个账号的群。
void GroupsPage::begin_session()
{
    list_->clear();
    findChild<QLabel*>("groupEmpty")->show();
}

// 一次收集名称与成员 ID，接口不提前指定网络编号或数据库结构。
void GroupsPage::create_group()
{
    QDialog dialog(this); dialog.setWindowTitle(tr("创建群聊")); dialog.setMinimumWidth(390);
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* name = new QLineEdit(&dialog); name->setPlaceholderText(tr("给群聊起个名字"));
    auto* members = new QLineEdit(&dialog); members->setPlaceholderText(tr("多个用户 ID 用逗号或空格分隔"));
    form->addRow(tr("群名称"), name); form->addRow(tr("邀请成员"), members); layout->addLayout(form);
    auto* note = new QLabel(tr("当前仅提供创建入口；服务器接入后才会真正创建群聊。"), &dialog);
    note->setWordWrap(true); note->setObjectName("mutedLabel"); layout->addWidget(note);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("提交"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消")); layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        QList<qint64> ids;
        for (const auto& token : members->text().split(QRegularExpression("[,，;；\\s]+"), Qt::SkipEmptyParts)) {
            bool valid = false; const auto id = token.toLongLong(&valid);
            if (!valid || id <= 0) { note->setText(tr("成员 ID 必须是正整数。")); return; }
            if (!ids.contains(id)) ids.append(id);
        }
        if (name->text().trimmed().isEmpty()) { note->setText(tr("请输入群名称。")); return; }
        emit create_requested(name->text().trimmed(), ids); dialog.accept();
    });
    dialog.exec();
}

// 未来创建或列表回包均可复用此接口，不能靠点击按钮伪造群 ID。
void GroupsPage::upsert_group(qint64 group_id, const QString& name, int member_count)
{
    findChild<QLabel*>("groupEmpty")->hide();
    QListWidgetItem* item = nullptr;
    for (int i = 0; i < list_->count(); ++i)
        if (list_->item(i)->data(Qt::UserRole).toLongLong() == group_id) item = list_->item(i);
    if (!item) { item = new QListWidgetItem(list_); item->setData(Qt::UserRole, group_id); }
    item->setText(tr("%1 · %2 人").arg(name).arg(member_count));
    item->setIcon(desktop::icon(desktop::Symbol::Group)); item->setSizeHint(QSize(240, 60));
}

// 偏好控件先恢复保存值再连接变更，避免初始化覆盖配置。
SettingsPage::SettingsPage(QWidget* parent) : QWidget(parent)
{
    setObjectName("settingsPage");
    auto* layout = page_layout(this, tr("设置"), tr("让聊天更符合你的习惯"));
    auto* card = new QFrame(this); card->setObjectName("card");
    auto* form = new QFormLayout(card); form->setContentsMargins(28, 28, 28, 28);
    form->setSpacing(24);
    send_mode_ = new QComboBox(card); send_mode_->setObjectName("sendMode");
    send_mode_->addItems({tr("Enter 发送 · Shift+Enter 换行"), tr("Ctrl+Enter 发送 · Enter 换行")});
    font_size_ = new QSpinBox(card); font_size_->setObjectName("messageFontSize");
    font_size_->setRange(12, 22); font_size_->setSuffix(tr(" px"));
    QSettings settings(desktop::preferences_path(), QSettings::IniFormat);
    send_mode_->setCurrentIndex(settings.value("chat/enter_to_send", true).toBool() ? 0 : 1);
    font_size_->setValue(settings.value("chat/font_size", 14).toInt());
    form->addRow(tr("发送快捷键"), send_mode_); form->addRow(tr("消息字号"), font_size_);
    auto* address = new QLabel(tr("服务地址使用程序旁的 config.ini，修改后重新启动客户端。"), card);
    address->setWordWrap(true); address->setObjectName("mutedLabel"); form->addRow(tr("连接"), address);
    layout->addWidget(card);
    auto* privacy = new QLabel(tr("本地只保存界面偏好与联系人备注，不保存密码或登录 Token。\n"
                                  "群聊、好友关系和消息送达状态由服务端后续提供。"), this);
    privacy->setWordWrap(true); privacy->setObjectName("mutedLabel"); layout->addWidget(privacy);
    layout->addStretch();
    auto* logout = new QPushButton(tr("退出当前账号"), this); layout->addWidget(logout, 0, Qt::AlignLeft);
    connect(logout, &QPushButton::clicked, this, &SettingsPage::logout_requested);
    connect(send_mode_, &QComboBox::currentIndexChanged, this, &SettingsPage::save);
    connect(font_size_, &QSpinBox::valueChanged, this, &SettingsPage::save);
}

// 当前偏好由主窗口应用到已创建的聊天页。
void SettingsPage::publish_preferences()
{
    emit preferences_changed(font_size_->value(), send_mode_->currentIndex() == 0);
}

// 设置立即生效且落盘，后续启动保持一致。
void SettingsPage::save()
{
    QSettings settings(desktop::preferences_path(), QSettings::IniFormat);
    settings.setValue("chat/font_size", font_size_->value());
    settings.setValue("chat/enter_to_send", send_mode_->currentIndex() == 0);
    publish_preferences();
}
