#include "chatpage.h"

#include "chatconnection.h"
#include "desktopui.h"
#include "llmassistant.h"
#include "messageview.h"
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QInputDialog>
#include <QKeyEvent>
#include <QMenu>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QToolButton>

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSplitter>
#include <QVBoxLayout>

#include <algorithm>

// 会话栏、聊天内容和空白引导独立组织，协议信号沿用既有连接。
ChatPage::ChatPage(ChatConnection* connection, QWidget* parent)
    : QWidget(parent), connection_(connection)
    , assistant_(new LlmAssistant(this))
{
    setObjectName("chatPage");
    auto* conversations = new QWidget(this);
    conversations->setObjectName("conversationPanel");
    conversations->setMinimumWidth(270);
    conversations->setMaximumWidth(360);
    auto* list_layout = new QVBoxLayout(conversations);
    list_layout->setContentsMargins(0, 0, 0, 0);
    list_layout->setSpacing(0);
    auto* top = new QWidget(conversations);
    auto* top_layout = new QVBoxLayout(top);
    top_layout->setContentsMargins(20, 23, 16, 14);
    auto* heading = new QHBoxLayout;
    auto* caption = new QLabel(tr("消息"), top);
    caption->setObjectName("pageTitle");
    heading->addWidget(caption);
    heading->addStretch();
    refresh_conversations_ = desktop::tool(desktop::Symbol::Refresh, tr("刷新最近会话"), top);
    refresh_conversations_->setObjectName("refreshConversations");
    heading->addWidget(refresh_conversations_);
    auto* add = desktop::tool(desktop::Symbol::Plus, tr("发起聊天 / 添加联系人 / 创建群聊"), top);
    add->setObjectName("newChat");
    auto* menu = new QMenu(add);
    menu->addAction(tr("发起私聊"), this, &ChatPage::new_conversation);
    menu->addAction(tr("添加联系人"), this, &ChatPage::add_contact_requested);
    menu->addAction(tr("创建群聊"), this, &ChatPage::create_group_requested);
    add->setMenu(menu);
    add->setPopupMode(QToolButton::InstantPopup);
    heading->addWidget(add);
    top_layout->addLayout(heading);
    search_ = new QLineEdit(top);
    search_->setObjectName("conversationSearch");
    search_->setPlaceholderText(tr("搜索会话、用户 ID、消息"));
    search_->addAction(desktop::icon(desktop::Symbol::Search), QLineEdit::LeadingPosition);
    search_->setClearButtonEnabled(true);
    top_layout->addWidget(search_);
    conversations_status_ = new QLabel(tr("登录后同步最近会话"), top);
    conversations_status_->setObjectName("conversationsStatus");
    conversations_status_->setTextFormat(Qt::PlainText);
    conversations_status_->setStyleSheet("color: #8b97aa; font-size: 11px;");
    top_layout->addWidget(conversations_status_);
    list_layout->addWidget(top);
    conversation_list_ = new QListWidget(conversations);
    conversation_list_->setObjectName("conversationList");
    conversation_list_->setItemDelegate(new ConversationDelegate(conversation_list_));
    conversation_list_->setMouseTracking(true);
    conversation_list_->setContextMenuPolicy(Qt::CustomContextMenu);
    list_layout->addWidget(conversation_list_, 1);
    auto* footer = new QWidget(conversations);
    auto* footer_layout = new QVBoxLayout(footer);
    footer_layout->setContentsMargins(16, 10, 16, 14);
    cache_status_ = new QLabel(tr("消息会保存在此设备"), footer);
    cache_status_->setObjectName("cacheStatus");
    cache_status_->setTextFormat(Qt::PlainText);
    cache_status_->setWordWrap(true);
    cache_status_->setStyleSheet("color: #8b97aa; font-size: 11px; padding-bottom: 4px;");
    footer_layout->addWidget(cache_status_);
    inbox_status_ = new QLabel(tr("登录后自动补读收件消息"), footer);
    inbox_status_->setObjectName("inboxStatus");
    inbox_status_->setWordWrap(true);
    inbox_status_->setTextFormat(Qt::PlainText);
    sync_inbox_ = new QPushButton(tr("补读收件消息"), footer);
    sync_inbox_->setObjectName("syncInbox");
    sync_inbox_->setToolTip(tr("补读当前账号所有会话收到的消息；不包含自己发出的历史。"));
    footer_layout->addWidget(inbox_status_);
    footer_layout->addWidget(sync_inbox_);
    list_layout->addWidget(footer);

    chat_stack_ = new QStackedWidget(this);
    auto* empty = new QWidget(chat_stack_);
    empty->setStyleSheet("background: #f5f7fb;");
    auto* empty_layout = new QVBoxLayout(empty);
    empty_layout->addStretch();
    auto* emblem = new QLabel(empty);
    emblem->setPixmap(desktop::avatar(0, "U", 76));
    empty_layout->addWidget(emblem, 0, Qt::AlignCenter);
    auto* empty_title = new QLabel(tr("每一次相遇，都值得聊聊"), empty);
    empty_title->setObjectName("emptyTitle");
    empty_layout->addSpacing(18);
    empty_layout->addWidget(empty_title, 0, Qt::AlignCenter);
    auto* detail = new QLabel(tr("选择左侧会话，或发起一段新的对话"), empty);
    detail->setObjectName("emptyDetail");
    empty_layout->addWidget(detail, 0, Qt::AlignCenter);
    auto* start = new QPushButton(tr("  发起聊天  "), empty);
    start->setObjectName("primaryButton");
    empty_layout->addSpacing(18);
    empty_layout->addWidget(start, 0, Qt::AlignCenter);
    empty_layout->addStretch();
    chat_stack_->addWidget(empty);

    auto* chat = new QWidget(chat_stack_);
    auto* chat_layout = new QVBoxLayout(chat);
    chat_layout->setContentsMargins(0, 0, 0, 0); chat_layout->setSpacing(0);
    auto* header = new QWidget(chat);
    header->setObjectName("chatHeader"); header->setFixedHeight(80);
    auto* header_layout = new QHBoxLayout(header);
    header_layout->setContentsMargins(26, 15, 20, 15);
    auto* labels = new QVBoxLayout;
    title_ = new QLabel(header); title_->setObjectName("sectionTitle");
    title_->setTextFormat(Qt::PlainText); labels->addWidget(title_);
    peer_status_ = new QLabel(tr("在线状态未知"), header);
    peer_status_->setObjectName("peerOnlineStatus");
    peer_status_->setTextFormat(Qt::PlainText);
    peer_status_->setStyleSheet("color: #8b97aa; font-size: 11px;");
    labels->addWidget(peer_status_);
    header_layout->addLayout(labels); header_layout->addStretch();
    refresh_status_ = desktop::tool(desktop::Symbol::Refresh, tr("查询对方在线状态"), header);
    refresh_status_->setObjectName("refreshPeerStatus");
    header_layout->addWidget(refresh_status_);
    auto* history = desktop::tool(desktop::Symbol::History, tr("查找聊天内容"), header);
    history->setObjectName("findMessages"); header_layout->addWidget(history);
    auto* more = desktop::tool(desktop::Symbol::More, tr("会话选项"), header);
    header_layout->addWidget(more);
    auto* options = new QMenu(more);
    options->addAction(tr("加载聊天记录 / 更早消息"), this, [this] { emit history_requested(current_peer_); });
    options->addAction(tr("清空本地展示"), this, [this] {
        clear_conversation(current_peer_);
    });
    more->setMenu(options); more->setPopupMode(QToolButton::InstantPopup);
    chat_layout->addWidget(header);
    message_search_ = new QLineEdit(chat);
    message_search_->setObjectName("messageSearch");
    message_search_->setPlaceholderText(tr("查找当前会话中的文字"));
    message_search_->setClearButtonEnabled(true); message_search_->hide();
    chat_layout->addWidget(message_search_);
    auto* history_bar = new QWidget(chat);
    auto* history_layout = new QHBoxLayout(history_bar);
    history_layout->setContentsMargins(26, 6, 20, 6);
    history_status_ = new QLabel(tr("可加载双方聊天记录"), history_bar);
    history_status_->setObjectName("historyStatus");
    history_status_->setTextFormat(Qt::PlainText);
    history_status_->setWordWrap(true);
    load_older_ = new QPushButton(tr("加载聊天记录"), history_bar);
    load_older_->setObjectName("loadOlderMessages");
    history_layout->addWidget(history_status_, 1);
    history_layout->addWidget(load_older_);
    chat_layout->addWidget(history_bar);
    transcript_ = new MessageView(chat);
    chat_layout->addWidget(transcript_, 1);

    auto* composer_panel = new QWidget(chat);
    composer_panel->setObjectName("composerPanel");
    auto* composer_layout = new QVBoxLayout(composer_panel);
    composer_layout->setContentsMargins(23, 8, 23, 14);
    composer_layout->setSpacing(2);
    auto* tools = new QHBoxLayout;
    auto* attachment_tools = new QWidget(composer_panel);
    attachment_tools->setObjectName("attachmentTools");
    auto* attachments = new QHBoxLayout(attachment_tools);
    attachments->setContentsMargins(0, 0, 0, 0);
    auto* smile = desktop::tool(desktop::Symbol::Smile, tr("表情"), composer_panel);
    auto* image = desktop::tool(desktop::Symbol::Image, tr("发送图片"), composer_panel);
    auto* file = desktop::tool(desktop::Symbol::File, tr("发送文件"), composer_panel);
    attachments->addWidget(smile); attachments->addWidget(image); attachments->addWidget(file);
    assistant_button_ = new QPushButton(tr("AI 私聊辅助"), composer_panel);
    assistant_button_->setObjectName("privateChatAssistant");
    auto* assistant_menu = new QMenu(assistant_button_);
    for (const auto& task : {tr("总结私聊"), tr("提取待办"), tr("生成回复草稿")})
        assistant_menu->addAction(task, this, [this, task] { request_ai_assistance(task); });
    assistant_button_->setMenu(assistant_menu);
    assistant_button_->setToolTip(tr("打开私聊后点击使用；首次使用时输入 API Key。请求前可检查并编辑最近 20 条消息。"));
    tools->addWidget(assistant_button_);
    connect(assistant_, &LlmAssistant::answer_received, this,
            [this](const QString& completed_task, const QString& answer) {
        if (completed_task == tr("生成回复草稿")) {
            const auto choice = QMessageBox::question(this, tr("回复草稿"), answer,
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (choice == QMessageBox::Yes) composer_->setPlainText(answer);
        } else {
            QMessageBox::information(this, completed_task, answer);
        }
        feedback_->setText(tr("AI 辅助已完成 · 内容由你决定是否使用"));
        update_controls();
    });
    connect(assistant_, &LlmAssistant::request_failed, this, [this](const QString& reason) {
        QMessageBox::warning(this, tr("AI 私聊辅助失败"), reason);
        feedback_->setText(tr("AI 请求失败 · 检查网络、密钥和模型配置后重试"));
        update_controls();
    });
    tools->addWidget(attachment_tools); tools->addStretch();
    composer_layout->addLayout(tools);
    auto* emojis = new QMenu(smile);
    for (const auto& face : {QStringLiteral("😊"), QStringLiteral("👍"), QStringLiteral("🎉"), QStringLiteral("❤️"), QStringLiteral("收到"), QStringLiteral("谢谢！")}) {
        emojis->addAction(face, this, [this, face] { composer_->insertPlainText(face); composer_->setFocus(); });
    }
    smile->setMenu(emojis); smile->setPopupMode(QToolButton::InstantPopup);
    // 附件选择只产生明确的业务意图，服务端上传协议后续从信号接入。
    connect(image, &QToolButton::clicked, this, [this] {
        const auto path = QFileDialog::getOpenFileName(this, tr("选择图片"), {}, tr("图片 (*.png *.jpg *.jpeg *.webp *.bmp)"));
        if (!path.isEmpty()) emit attachment_requested(current_peer_, path, true);
    });
    connect(file, &QToolButton::clicked, this, [this] {
        const auto path = QFileDialog::getOpenFileName(this, tr("选择文件"));
        if (!path.isEmpty()) emit attachment_requested(current_peer_, path, false);
    });
    composer_ = new QPlainTextEdit(composer_panel);
    composer_->setObjectName("messageComposer");
    composer_->setPlaceholderText(tr("发送消息…")); composer_->setFixedHeight(88);
    composer_->installEventFilter(this);
    composer_layout->addWidget(composer_);
    auto* actions = new QHBoxLayout;
    feedback_ = new QLabel(composer_panel); feedback_->setObjectName("messageFeedback");
    feedback_->setTextFormat(Qt::PlainText); feedback_->setWordWrap(true);
    actions->addWidget(feedback_, 1);
    send_ = new QPushButton(tr("发送"), composer_panel);
    send_->setObjectName("sendMessage"); send_->setFixedSize(88, 32);
    actions->addWidget(send_); composer_layout->addLayout(actions);
    chat_layout->addWidget(composer_panel);
    chat_stack_->addWidget(chat);
    auto* splitter = new QSplitter(Qt::Horizontal, this);
    splitter->addWidget(conversations); splitter->addWidget(chat_stack_);
    splitter->setChildrenCollapsible(false); splitter->setStretchFactor(1, 1);
    splitter->setSizes({290, 740});
    auto* layout = new QHBoxLayout(this); layout->setContentsMargins(0, 0, 0, 0); layout->addWidget(splitter);

    connect(start, &QPushButton::clicked, this, &ChatPage::new_conversation);
    connect(search_, &QLineEdit::textChanged, this, &ChatPage::filter_conversations);
    connect(refresh_status_, &QToolButton::clicked, this, &ChatPage::refresh_peer_status);
    connect(connection_, &ChatConnection::peer_status_received, this, [this](qint64 peer, bool online) {
        if (!connected_ || current_peer_ <= 0 || peer != current_peer_) return;
        peer_status_->setText(online ? tr("● 在线") : tr("○ 离线"));
        peer_status_->setStyleSheet(online ? "color: #20a79b; font-size: 11px;"
                                         : "color: #8b97aa; font-size: 11px;");
        peer_status_->setToolTip(tr("跨服务在线状态，约每 5 秒重查；服务故障还需等待租约过期。不代表消息送达或已读。"));
    });
    connect(connection_, &ChatConnection::peer_status_failed, this, [this](qint64 peer, const QString& reason) {
        if (!connected_ || current_peer_ <= 0 || peer != current_peer_) return;
        peer_status_->setText(tr("在线状态未知 · 可刷新"));
        peer_status_->setStyleSheet("color: #8b97aa; font-size: 11px;");
        peer_status_->setToolTip(reason);
    });
    connect(search_, &QLineEdit::returnPressed, this, [this] { emit user_search_requested(search_->text()); });
    connect(history, &QToolButton::clicked, this, [this] {
        message_search_->setVisible(!message_search_->isVisible());
        if (message_search_->isVisible()) message_search_->setFocus();
        else message_search_->clear();
    });
    connect(message_search_, &QLineEdit::textChanged, this, [this] { render_conversation(); });
    connect(load_older_, &QPushButton::clicked, this, [this] { emit history_requested(current_peer_); });
    connect(conversation_list_, &QListWidget::customContextMenuRequested, this, &ChatPage::conversation_menu);
    connect(conversation_list_, &QListWidget::currentItemChanged,
            this, [this](QListWidgetItem* item) { select_conversation(item); });
    connect(send_, &QPushButton::clicked, this, &ChatPage::send_current_message);
    connect(composer_, &QPlainTextEdit::textChanged, this, &ChatPage::update_controls);
    connect(connection_, &ChatConnection::message_saved, this, [this](const ChatMessage& message) {
        sending_ = false;
        append_message(message, false, cache_messages({message}));
        sort_conversations();
        if (current_peer_ == message.recipient_id && composer_->toPlainText() == message.text)
            composer_->clear();
        feedback_->setText(tr("已保存 · 尚无送达确认")); update_controls();
    });
    // 同步只更新消息与缓存；本人其他连接发出的消息不清草稿，也不结束本次发送。
    connect(connection_, &ChatConnection::message_synced, this, [this](const ChatMessage& message) {
        if (append_message(message, false, cache_messages({message}))) {
            feedback_->setText(message.status == ChatMessage::Status::Saved
                ? tr("已同步本人发出的消息")
                : tr("收到 %1 的新消息").arg(peer_name(message.sender_id)));
        }
        sort_conversations();
    });
    connect(refresh_conversations_, &QToolButton::clicked, connection_, &ChatConnection::sync_conversations);
    connect(connection_, &ChatConnection::conversations_sync_started, this, [this] {
        conversations_syncing_ = true;
        conversations_status_->setText(tr("正在同步会话…"));
        conversations_status_->setToolTip(QString());
        update_controls();
    });
    connect(connection_, &ChatConnection::conversations_page_received, this,
            [this](const QVector<ChatConversation>& conversations) {
        // 一页最后消息共用缓存事务；只更新消息，不改未读数或历史进度。
        QVector<ChatMessage> messages;
        for (const auto& conversation : conversations) messages.push_back(conversation.last_message);
        const auto observed_at = cache_messages(messages);
        for (const auto& conversation : conversations) {
            append_message(conversation.last_message, true, observed_at);
            emit peer_username_received(conversation.peer_id, conversation.username);
        }
        sort_conversations();
        if (current_peer_ == 0 && conversation_list_->count() > 0)
            conversation_list_->setCurrentRow(0);
        render_conversation(true);
        update_controls();
    });
    connect(connection_, &ChatConnection::conversations_sync_finished, this, [this] {
        conversations_syncing_ = false;
        conversations_status_->setText(tr("最近会话已同步"));
        conversations_status_->setToolTip(tr("刷新会从最新会话重新查询；消息内容可继续加载聊天记录。"));
        update_controls();
    });
    connect(connection_, &ChatConnection::conversations_sync_failed, this, [this](const QString& reason) {
        conversations_syncing_ = false;
        conversations_status_->setText(tr("同步未完成 · 点击上方刷新重试"));
        conversations_status_->setToolTip(reason);
        update_controls();
    });
    connect(sync_inbox_, &QPushButton::clicked, connection_, &ChatConnection::sync_inbox);
    connect(connection_, &ChatConnection::inbox_sync_started, this, [this] {
        inbox_syncing_ = true;
        inbox_status_->setText(tr("正在补读收件消息…"));
        update_controls();
    });
    connect(connection_, &ChatConnection::inbox_page_received, this,
            [this](const QVector<ChatMessage>& messages) {
        const auto observed_at = cache_messages(messages);
        for (const auto& message : messages) append_message(message, false, observed_at);
        sort_conversations();
    });
    connect(connection_, &ChatConnection::inbox_sync_finished, this, [this] {
        inbox_syncing_ = false;
        inbox_status_->setText(tr("收件消息已补读 · 不代表已读"));
        update_controls();
    });
    connect(connection_, &ChatConnection::inbox_sync_failed, this, [this](const QString& reason) {
        inbox_syncing_ = false;
        inbox_status_->setText(reason);
        update_controls();
    });
    // 结果按请求的 peer 归档，等待期间切换会话不改变结果归属。
    connect(connection_, &ChatConnection::history_page_received, this,
            [this](qint64 peer, const QVector<ChatMessage>& messages, qint64 cursor, bool has_more) {
        const auto observed_at = cache_messages(messages);
        for (const auto& message : messages) append_message(message, true, observed_at);
        sort_conversations();
        auto& conversation = conversations_[peer];
        conversation.history_cursor = cursor;
        conversation.history_loaded = true;
        conversation.history_has_more = has_more;
        conversation.history_error.clear();
        if (current_peer_ == peer) render_conversation(true);
        filter_conversations();
        update_controls();
    });
    connect(connection_, &ChatConnection::history_failed, this,
            [this](qint64 peer, const QString& reason) {
        conversations_[peer].history_error = reason;
        update_controls();
    });
    connect(connection_, &ChatConnection::message_rejected, this, [this](const QString& reason) {
        sending_ = false; feedback_->setText(tr("发送失败：%1").arg(reason)); update_controls();
    });
    render_conversation(); update_controls();
}

// 清空账号相关的数据后再开放操作，避免换账号看见上一次登录的消息。
void ChatPage::begin_session(qint64 user_id)
{
    user_id_ = user_id;
    current_peer_ = 0;
    sending_ = false;
    connected_ = true;
    inbox_syncing_ = false;
    conversations_syncing_ = false;
    conversations_status_->setText(tr("等待同步最近会话…"));
    conversations_status_->setToolTip(QString());
    inbox_status_->setText(tr("等待补读收件消息…"));
    conversations_.clear();
    peer_names_.clear();
    search_->clear();
    message_search_->clear();
    conversation_list_->clear();
    composer_->clear();
    feedback_->setText(tr("输入对方用户 ID，或等待收到新消息。"));
    if (!local_store_.open_for_user(user_id)) {
        cache_status_->setText(tr("本地缓存不可用 · 本次仍可聊天"));
        cache_status_->setToolTip(local_store_.error());
    }
    render_conversation();
    update_controls();
}

// 先完整读取缓存，再合并到已初始化的当前账号；不复用缓存最大 ID 推进网络游标。
void ChatPage::restore_local_messages()
{
    const auto cached = local_store_.load_messages();
    if (!local_store_.error().isEmpty()) {
        cache_status_->setText(tr("本地缓存读取失败 · 可继续联网加载"));
        cache_status_->setToolTip(local_store_.error());
        return;
    }
    for (const auto& entry : cached) append_message(entry.message, true, entry.observed_at);
    sort_conversations();
    if (conversation_list_->count() > 0) conversation_list_->setCurrentRow(0);
    cache_status_->setText(cached.isEmpty() ? tr("消息会保存在此设备")
        : tr("已恢复 %1 条本地消息").arg(cached.size()));
    cache_status_->setToolTip(tr("此设备缓存：%1\n时间为首次缓存时间；未读数本次重新统计。").arg(local_store_.path()));
    filter_conversations();
    render_conversation();
    update_controls();
}

// 本地写入失败不改变服务端保存结果；下一次网络批次仍可尝试缓存。
QString ChatPage::cache_messages(const QVector<ChatMessage>& messages)
{
    const auto observed_at = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
    if (!local_store_.save_messages(messages, observed_at)) {
        cache_status_->setText(tr("本地保存失败 · 本次消息仍可查看"));
        cache_status_->setToolTip(local_store_.error());
    } else {
        cache_status_->setText(tr("消息已保存在此设备"));
        cache_status_->setToolTip(tr("此设备缓存：%1\n清空本次展示不会删除缓存。").arg(local_store_.path()));
    }
    return observed_at;
}

// 列表项重排时屏蔽临时选择事件，避免清空或覆盖当前会话的草稿。
void ChatPage::sort_conversations()
{
    QSignalBlocker blocker(conversation_list_);
    auto* selected = conversation_list_->currentItem();
    QVector<QListWidgetItem*> items;
    while (conversation_list_->count() > 0) items.push_back(conversation_list_->takeItem(0));
    std::stable_sort(items.begin(), items.end(), [](const auto* left, const auto* right) {
        const bool left_pinned = left->data(ConversationDelegate::Pinned).toBool();
        const bool right_pinned = right->data(ConversationDelegate::Pinned).toBool();
        if (left_pinned != right_pinned) return left_pinned;
        return left->data(ConversationDelegate::LastMessageId).toLongLong()
            > right->data(ConversationDelegate::LastMessageId).toLongLong();
    });
    for (auto* item : items) conversation_list_->addItem(item);
    if (selected) conversation_list_->setCurrentItem(selected);
    filter_conversations();
}

// 连接结束不推断在途消息是否落库，保留正文让用户自行确认。
void ChatPage::set_connected(bool connected)
{
    connected_ = connected;
    if (!connected_) {
        inbox_syncing_ = false;
        conversations_syncing_ = false;
        conversations_status_->setText(tr("连接已断开 · 已保留当前会话"));
        inbox_status_->setText(tr("连接已断开，重新登录后从头补读。"));
        feedback_->setText(sending_
            ? tr("连接已断开，上一条发送结果未知；正文已保留。")
            : tr("连接已断开，可查看本次消息；请返回登录后重新连接。"));
        sending_ = false;
        peer_status_->setText(tr("在线状态未知 · 连接已断开"));
        peer_status_->setStyleSheet("color: #8b97aa; font-size: 11px;");
    }
    update_controls();
}

// 先保存旧会话草稿，再恢复新会话草稿；等待保存确认时列表已禁用。
void ChatPage::select_conversation(QListWidgetItem* item)
{
    if (current_peer_ > 0) {
        conversations_[current_peer_].draft = composer_->toPlainText();
    }
    current_peer_ = item ? item->data(Qt::UserRole).toLongLong() : 0;
    composer_->setPlainText(current_peer_ > 0
        ? conversations_[current_peer_].draft : QString());
    if (current_peer_ > 0) conversations_[current_peer_].unread = 0;
    message_search_->clear();
    render_conversation();
    update_controls();
    refresh_peer_status();
}

// 当前私聊取得快照并替换订阅；没有选中对象时取消订阅，不轮询所有联系人。
void ChatPage::refresh_peer_status()
{
    peer_status_->setText(!connected_ ? tr("在线状态未知 · 连接已断开")
        : current_peer_ > 0 ? tr("正在查询在线状态…") : tr("请选择聊天对象"));
    peer_status_->setStyleSheet("color: #8b97aa; font-size: 11px;");
    peer_status_->setToolTip(QString());
    if (connected_) connection_->query_peer_status(current_peer_);
}

// 先进入等待状态再提交，兼容本地长度校验同步发出失败信号。
void ChatPage::send_current_message()
{
    if (!send_->isEnabled()) {
        return;
    }
    sending_ = true;
    feedback_->setText(tr("正在等待服务器保存结果…"));
    update_controls();
    if (!connection_->send_message(current_peer_, composer_->toPlainText())) {
        sending_ = false;
        update_controls();
    }
}

// 推送可能先于旧页到达，按消息 ID 插入；重复消息不改摘要或未读数。
bool ChatPage::append_message(const ChatMessage& message, bool historical, const QString& observed_at)
{
    const auto peer_id = message.status == ChatMessage::Status::Saved
        ? message.recipient_id : message.sender_id;
    auto& messages = conversations_[peer_id].messages;
    const auto existing = std::lower_bound(messages.begin(), messages.end(), message.id,
        [](const ChatMessage& entry, qint64 id) { return entry.id < id; });
    const bool inserted = existing == messages.end() || existing->id != message.id;
    if (!inserted) {
        return false;
    }
    const bool latest = messages.isEmpty() || message.id >= messages.back().id;
    messages.insert(existing, message);
    auto& conversation = conversations_[peer_id];
    if (inserted && latest) {
        // 缓存恢复沿用首次观察时间，重复补读不把旧会话时间改成当前时间。
        const auto date_time = QDateTime::fromString(observed_at, Qt::ISODateWithMs);
        const auto days = date_time.date().daysTo(QDate::currentDate());
        conversation.last_time = !date_time.isValid() ? QString()
            : days == 0 ? date_time.toString("HH:mm")
            : days == 1 ? tr("昨天") : date_time.toString("MM/dd");
    }
    if (inserted && !historical && current_peer_ != peer_id
        && message.status == ChatMessage::Status::Received) ++conversation.unread;
    auto* item = ensure_conversation(peer_id);
    item->setData(ConversationDelegate::Preview, messages.back().text.simplified());
    item->setData(ConversationDelegate::Time, conversation.last_time);
    item->setData(ConversationDelegate::Unread, conversation.unread);
    item->setData(ConversationDelegate::LastMessageId, messages.back().id);
    // 一页历史全部合并后统一渲染；不自动选择后台会话或增加未读提示。
    if (historical) return inserted;
    if (current_peer_ == 0) {
        conversation_list_->setCurrentItem(item);
    }
    if (current_peer_ == peer_id) {
        const auto* scroll = transcript_->verticalScrollBar();
        render_conversation(scroll->value() < scroll->maximum() - 24);
    } else {
        item->setData(ConversationDelegate::Unread, conversation.unread);
    }
    filter_conversations();
    return inserted;
}

// 少量会话直接扫描现有列表，避免维护第二份用户 ID 到控件的索引。
QListWidgetItem* ChatPage::ensure_conversation(qint64 peer_id)
{
    for (int row = 0; row < conversation_list_->count(); ++row) {
        auto* item = conversation_list_->item(row);
        if (item->data(Qt::UserRole).toLongLong() == peer_id) {
            return item;
        }
    }
    auto* item = new QListWidgetItem(tr("用户 %1").arg(peer_id), conversation_list_);
    item->setData(Qt::UserRole, peer_id);
    item->setData(ConversationDelegate::Name, peer_name(peer_id));
    item->setData(ConversationDelegate::Preview, tr("开始新的对话"));
    emit peer_discovered(peer_id);
    return item;
}

// 视图只读消息数据；当前会话切换到气泡页，没有会话时显示引导页。
void ChatPage::render_conversation(bool preserve_position)
{
    chat_stack_->setCurrentIndex(current_peer_ > 0 ? 1 : 0);
    title_->setText(peer_name(current_peer_));
    title_->setToolTip(tr("用户 ID：%1").arg(current_peer_));
    if (auto* item = conversation_list_->currentItem()) {
        item->setData(ConversationDelegate::Unread, 0);
    }
    const auto found = conversations_.constFind(current_peer_);
    transcript_->display(found == conversations_.cend() ? QVector<ChatMessage>{} : found->messages,
                         user_id_, peer_name(current_peer_), font_size_, message_search_->text(),
                         preserve_position);
}

// 协议没有历史请求序号，全连接只等待一页；长期进度始终保存在各自会话中。
void ChatPage::load_history(qint64 peer_id)
{
    if (!connected_ || peer_id <= 0 || connection_->is_history_loading()) return;
    auto& conversation = conversations_[peer_id];
    if (conversation.history_loaded && !conversation.history_has_more) return;
    conversation.history_error.clear();
    connection_->read_history(peer_id, conversation.history_cursor);
    update_controls();
}

// 在途历史未完成时不清空，避免将旧请求的响应应用到重置后的游标。
void ChatPage::clear_conversation(qint64 peer_id)
{
    if (peer_id <= 0) return;
    if (connection_->is_history_loading()) {
        feedback_->setText(tr("请等待本次历史加载完成后再清空展示。"));
        return;
    }
    auto& conversation = conversations_[peer_id];
    conversation.messages.clear();
    conversation.unread = 0;
    conversation.history_cursor = 0;
    conversation.history_loaded = false;
    conversation.history_has_more = true;
    conversation.history_error.clear();
    auto* item = ensure_conversation(peer_id);
    item->setData(ConversationDelegate::Preview, tr("开始新的对话"));
    item->setData(ConversationDelegate::Unread, 0);
    render_conversation();
    filter_conversations();
    update_controls();
    feedback_->setText(tr("仅清空本次展示；本地缓存和服务器记录保留，重新登录或加载历史可恢复。"));
}

// 允许断线后切换已有会话查看；在途发送期间避免正文与目标发生变化。
void ChatPage::update_controls()
{
    refresh_status_->setEnabled(connected_ && current_peer_ > 0);
    conversation_list_->setEnabled(!sending_);
    sync_inbox_->setEnabled(connected_ && !inbox_syncing_);
    refresh_conversations_->setEnabled(connected_ && !conversations_syncing_);
    const auto conversation = conversations_.constFind(current_peer_);
    const bool exhausted = conversation != conversations_.cend()
        && conversation->history_loaded && !conversation->history_has_more;
    const bool loading = connection_->is_history_loading();
    load_older_->setEnabled(connected_ && current_peer_ > 0 && !loading && !exhausted);
    load_older_->setText(loading ? tr("正在加载…")
        : exhausted ? tr("已加载全部记录")
        : conversation != conversations_.cend() && conversation->history_loaded
            ? tr("加载更早消息") : tr("加载聊天记录"));
    history_status_->setText(!connected_ ? tr("连接已断开，重新登录后可加载历史。")
        : conversation != conversations_.cend() && !conversation->history_error.isEmpty()
            ? conversation->history_error
        : loading ? tr("正在加载历史，可继续聊天或切换会话。")
        : exhausted ? tr("已到最早记录 · 不代表对方已读")
        : tr("双向聊天记录 · 每次加载一页"));
    const bool editable = connected_ && current_peer_ > 0 && !sending_;
    composer_->setEnabled(editable);
    findChild<QWidget*>("attachmentTools")->setEnabled(editable);
    assistant_button_->setEnabled(editable && assistant_->is_ready());
    assistant_button_->setToolTip(!connected_ ? tr("聊天连接断开，请重新登录。")
        : current_peer_ <= 0 ? tr("先打开一个私聊。")
        : sending_ ? tr("等待当前消息保存完成后即可使用。")
        : assistant_->has_api_key() ? tr("选择摘要、待办或回复草稿；请求前可检查最近 20 条消息。")
        : tr("点击后输入 DeepSeek API Key；密钥只保存在本次运行内存中。"));
    send_->setEnabled(editable && !composer_->toPlainText().trimmed().isEmpty());
}

// 用户先检查模型将收到的上下文；模型输出只展示，回复草稿需再次确认后才进入输入框。
void ChatPage::request_ai_assistance(const QString& task)
{
    if (!connected_ || !assistant_->is_ready()) return;
    if (current_peer_ <= 0) {
        QMessageBox::information(this, tr("AI 私聊辅助"), tr("请先打开一个私聊。"));
        return;
    }
    if (!assistant_->has_api_key()) {
        QInputDialog key_dialog(this);
        key_dialog.setWindowTitle(tr("DeepSeek API Key"));
        key_dialog.setLabelText(tr("首次使用请输入 API Key。密钥只保存在本次客户端运行内存中："));
        key_dialog.setTextEchoMode(QLineEdit::Password);
        key_dialog.setOkButtonText(tr("继续"));
        key_dialog.setCancelButtonText(tr("取消"));
        if (key_dialog.exec() != QDialog::Accepted || key_dialog.textValue().trimmed().isEmpty()) return;
        assistant_->set_api_key(key_dialog.textValue().trimmed());
    }
    const auto found = conversations_.constFind(current_peer_);
    const auto messages = assistant_->context_preview(
        found == conversations_.cend() ? QVector<ChatMessage>{} : found->messages, user_id_);
    if (messages.isEmpty()) {
        QMessageBox::information(this, tr("AI 私聊辅助"), tr("当前会话还没有可供分析的聊天消息。"));
        return;
    }

    QDialog dialog(this);
    dialog.setWindowTitle(task + tr(" · 检查发送内容"));
    dialog.resize(620, 460);
    auto* layout = new QVBoxLayout(&dialog);
    auto* notice = new QLabel(tr("以下内容将发送给配置的外部大模型。可先删改，再点击继续。"), &dialog);
    notice->setWordWrap(true);
    auto* preview = new QPlainTextEdit(messages, &dialog);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Ok, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("继续请求"));
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(notice);
    layout->addWidget(preview, 1);
    layout->addWidget(buttons);
    if (dialog.exec() != QDialog::Accepted || preview->toPlainText().trimmed().isEmpty()) return;

    assistant_button_->setEnabled(false);
    feedback_->setText(tr("正在请求大模型…"));
    assistant_->assist(task, preview->toPlainText());
}

// 联系人及搜索结果复用同一私聊入口。
void ChatPage::open_peer(qint64 peer_id)
{
    if (peer_id <= 0 || sending_ || !connected_) return;
    search_->clear();
    conversation_list_->setCurrentItem(ensure_conversation(peer_id));
}

// 备注修改后更新列表与当前气泡中的名字。
void ChatPage::set_peer_name(qint64 peer_id, const QString& name)
{
    peer_names_[peer_id] = name;
    for (int row = 0; row < conversation_list_->count(); ++row) {
        auto* item = conversation_list_->item(row);
        if (item->data(Qt::UserRole).toLongLong() == peer_id)
            item->setData(ConversationDelegate::Name, peer_name(peer_id));
    }
    if (current_peer_ == peer_id) render_conversation(true);
    filter_conversations();
}

// 缺少服务端资料时以明确的用户 ID 命名，不虚构昵称或在线状态。
QString ChatPage::peer_name(qint64 peer_id) const
{
    return peer_names_.value(peer_id, tr("用户 %1").arg(peer_id));
}

// 设置立即应用到正文和快捷键，不改变服务器协议。
void ChatPage::apply_preferences(int font_size, bool enter_to_send)
{
    font_size_ = font_size;
    enter_to_send_ = enter_to_send;
    send_->setToolTip(enter_to_send ? tr("Enter 发送，Shift+Enter 换行") : tr("Ctrl+Enter 发送，Enter 换行"));
    render_conversation();
}

// 只截获用户选择的发送组合键，其余交给编辑器处理。
bool ChatPage::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == composer_ && event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) {
            const auto modifiers = key->modifiers();
            const bool submit = enter_to_send_ ? modifiers == Qt::NoModifier
                                               : modifiers == Qt::ControlModifier;
            if (submit) { send_current_message(); return true; }
        }
    }
    return QWidget::eventFilter(watched, event);
}

// 搜索会话名、ID 与本次消息，隐藏项不删除已有数据或草稿。
void ChatPage::filter_conversations()
{
    const auto query = search_->text().trimmed();
    for (int row = 0; row < conversation_list_->count(); ++row) {
        auto* item = conversation_list_->item(row);
        auto haystack = item->data(ConversationDelegate::Name).toString() + " "
            + item->data(Qt::UserRole).toString() + " " + item->data(ConversationDelegate::Preview).toString();
        const auto conversation = conversations_.constFind(item->data(Qt::UserRole).toLongLong());
        if (conversation != conversations_.cend()) {
            for (const auto& message : conversation->messages) haystack += " " + message.text;
        }
        item->setHidden(!query.isEmpty() && !haystack.contains(query, Qt::CaseInsensitive));
    }
}

// 置顶和清空仅影响本地界面，点击前先固定菜单对应的用户 ID。
void ChatPage::conversation_menu(const QPoint& position)
{
    auto* item = conversation_list_->itemAt(position);
    if (!item || sending_) return;
    const auto peer = item->data(Qt::UserRole).toLongLong();
    QMenu menu(this);
    menu.addAction(conversations_[peer].pinned ? tr("取消置顶") : tr("置顶会话"), this, [this, item, peer] {
        auto& conversation = conversations_[peer]; conversation.pinned = !conversation.pinned;
        item->setData(ConversationDelegate::Pinned, conversation.pinned);
        sort_conversations();
    });
    auto* clear = menu.addAction(tr("清空本次展示（保留缓存）"), this, [this, peer] {
        clear_conversation(peer);
    });
    clear->setToolTip(tr("重新登录或加载聊天记录可恢复；不删除本地缓存与服务器记录。"));
    menu.exec(conversation_list_->viewport()->mapToGlobal(position));
}

// 模态输入只收集接收方，不创建线程、不把未验证账号标记为好友。
void ChatPage::new_conversation()
{
    if (!connected_ || sending_) return;
    bool accepted = false;
    const auto text = QInputDialog::getText(this, tr("发起聊天"), tr("对方用户 ID"),
                                           QLineEdit::Normal, {}, &accepted);
    if (!accepted) return;
    bool valid = false;
    const auto peer_id = text.trimmed().toLongLong(&valid);
    if (!valid || peer_id <= 0) {
        QMessageBox::information(this, tr("发起聊天"), tr("请输入有效的正整数用户 ID。"));
        return;
    }
    open_peer(peer_id);
}
