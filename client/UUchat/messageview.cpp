#include "messageview.h"

#include "desktopui.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QScrollBar>
#include <QFontMetrics>
#include <QTimer>
#include <QVBoxLayout>

// delegate 仅借用 model，绘制时不保存任何列表项地址。
ConversationDelegate::ConversationDelegate(QObject* parent) : QStyledItemDelegate(parent) {}

// 按头像、两行文字和尾部状态依次绘制，避免每个列表项创建复杂的控件树。
void ConversationDelegate::paint(QPainter* p, const QStyleOptionViewItem& option,
                                  const QModelIndex& index) const
{
    p->save();
    p->setRenderHint(QPainter::Antialiasing);
    const auto r = option.rect.adjusted(8, 2, -8, -2);
    const bool selected = option.state & QStyle::State_Selected;
    p->setPen(Qt::NoPen);
    if (selected || (option.state & QStyle::State_MouseOver)) {
        p->setBrush(selected ? QColor("#e1eeff") : QColor("#f0f4fa"));
        p->drawRoundedRect(r, 9, 9);
    }
    const auto name = index.data(Name).toString();
    p->drawPixmap(r.left() + 12, r.top() + 14,
                  desktop::avatar(index.data(Peer).toLongLong(), name, 42));
    const int left = r.left() + 66;
    const int width = r.width() - 90;
    QFont font = option.font;
    font.setPixelSize(14); font.setWeight(QFont::Medium); p->setFont(font);
    p->setPen(QColor("#273348"));
    p->drawText(QRect(left, r.top() + 13, width - 25, 23), Qt::AlignVCenter,
                QFontMetrics(font).elidedText(name, Qt::ElideRight, width - 25));
    font.setPixelSize(11); font.setWeight(QFont::Normal); p->setFont(font);
    p->setPen(QColor("#939dad"));
    p->drawText(QRect(r.right() - 49, r.top() + 16, 39, 17), Qt::AlignRight,
                index.data(Time).toString());
    const int unread = index.data(Unread).toInt();
    p->drawText(QRect(left, r.top() + 39, width - (unread ? 20 : 0), 19),
                Qt::AlignVCenter, QFontMetrics(font).elidedText(
                    index.data(Preview).toString(), Qt::ElideRight, width - 20));
    if (unread > 0) {
        p->setBrush(QColor("#fa6274")); p->setPen(Qt::NoPen);
        p->drawRoundedRect(QRect(r.right() - 30, r.top() + 41, 21, 17), 8, 8);
        p->setPen(Qt::white);
        p->drawText(QRect(r.right() - 30, r.top() + 40, 21, 18), Qt::AlignCenter,
                    unread > 99 ? QStringLiteral("99+") : QString::number(unread));
    }
    if (index.data(Pinned).toBool()) {
        p->setPen(QColor("#a2b3c8")); p->drawText(r.left() + 4, r.top() + 11, "•");
    }
    p->restore();
}

// 头像与两行文字占 76 像素，适合中等密度的桌面列表。
QSize ConversationDelegate::sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const
{
    return QSize(270, 76);
}

// 自动调整内容宽度，父布局负责消息区的剩余高度。
MessageView::MessageView(QWidget* parent) : QScrollArea(parent), content_(new QWidget(this))
{
    setObjectName("messageTranscript");
    setWidgetResizable(true);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    content_->setStyleSheet("background: #f5f7fb;");
    rows_ = new QVBoxLayout(content_);
    // 内容高度随气泡布局立即更新，滚动范围才能在恢复阅读锚点前确定。
    rows_->setSizeConstraint(QLayout::SetMinAndMaxSize);
    rows_->setContentsMargins(26, 20, 26, 24);
    rows_->setSpacing(18);
    setWidget(content_);
}

// 每次切换或新增消息从数据重建可见气泡，当前 MVP 无需虚拟化长历史列表。
void MessageView::display(const QVector<ChatMessage>& messages, qint64 self_id,
                          const QString& peer_name, int font_size, const QString& filter,
                          bool preserve_position)
{
    // 第 1 步：记录顶部可见消息的 ID 与相对位置，重建后仍让它停在同一处。
    qint64 anchor_id = 0;
    int anchor_y = 0;
    const int old_position = verticalScrollBar()->value();
    if (preserve_position) {
        for (int i = 0; i < rows_->count(); ++i) {
            const auto* row = rows_->itemAt(i)->widget();
            if (!row || !row->property("messageId").isValid()) continue;
            const int y = row->mapTo(viewport(), QPoint()).y();
            if (y + row->height() > 0) {
                anchor_id = row->property("messageId").toLongLong();
                anchor_y = y;
                break;
            }
        }
    }
    const auto revision = ++display_revision_;
    while (auto* item = rows_->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    plain_text_.clear();
    for (const auto& message : messages) {
        if (!filter.isEmpty() && !message.text.contains(filter, Qt::CaseInsensitive)) continue;
        const bool own = message.sender_id == self_id;
        auto* row = new QWidget(content_);
        row->setProperty("messageId", message.id);
        auto* horizontal = new QHBoxLayout(row);
        horizontal->setContentsMargins(0, 0, 0, 0);
        horizontal->setSpacing(10);
        auto* portrait = new QLabel(row);
        portrait->setPixmap(desktop::avatar(message.sender_id, own ? tr("我") : peer_name, 34));
        portrait->setFixedSize(34, 34);
        auto* body = new QWidget(row);
        auto* vertical = new QVBoxLayout(body);
        vertical->setContentsMargins(0, 0, 0, 0);
        vertical->setSpacing(5);
        auto* name = new QLabel(own ? tr("我") : peer_name, body);
        name->setTextFormat(Qt::PlainText);
        name->setStyleSheet("color: #8c98aa; font-size: 11px;");
        auto* bubble = new QLabel(message.text, body);
        bubble->setTextFormat(Qt::PlainText);
        bubble->setTextInteractionFlags(Qt::TextSelectableByMouse);
        bubble->setWordWrap(true);
        bubble->setMaximumWidth(410);
        bubble->setMinimumWidth(36);
        bubble->setStyleSheet(QString(
            "QLabel { background: %1; color: %2; border-radius: 11px; "
            "padding: 11px 15px; font-size: %3px; }")
                .arg(own ? "#0099ff" : "#ffffff", own ? "#ffffff" : "#29364a")
                .arg(font_size));
        // 显式按内容选宽，避免 QLabel 的换行 sizeHint 把短句压成窄竖条。
        QFont text_font("Microsoft YaHei"); text_font.setPixelSize(font_size);
        const QFontMetrics metrics(text_font);
        int text_width = 0;
        for (const auto& line : message.text.split('\n'))
            text_width = qMax(text_width, metrics.horizontalAdvance(line));
        const int available = qMax(140, viewport()->width() - 150);
        bubble->setFixedWidth(qBound(62, text_width + 34, qMin(410, available)));
        const auto state = message.status == ChatMessage::Status::Saved ? tr("已保存") : tr("已接收");
        auto* status = new QLabel(tr("%1 · #%2").arg(state).arg(message.id), body);
        status->setStyleSheet("color: #a1abba; font-size: 10px;");
        const auto align = own ? Qt::AlignRight : Qt::AlignLeft;
        vertical->addWidget(name, 0, align);
        vertical->addWidget(bubble, 0, align);
        vertical->addWidget(status, 0, align);
        if (own) horizontal->addStretch(1);
        else horizontal->addWidget(portrait, 0, Qt::AlignTop);
        horizontal->addWidget(body, 0, Qt::AlignTop);
        if (own) horizontal->addWidget(portrait, 0, Qt::AlignTop);
        else horizontal->addStretch(1);
        rows_->addWidget(row);
        plain_text_ += QString("%1 · %2 #%3\n%4\n")
            .arg(own ? tr("我") : peer_name, state).arg(message.id).arg(message.text);
    }
    if (plain_text_.isEmpty()) {
        auto* empty = new QLabel(filter.isEmpty()
            ? tr("从一句「你好」开始吧") : tr("没有找到匹配的消息"), content_);
        empty->setAlignment(Qt::AlignCenter);
        empty->setStyleSheet("color: #a4afbf; padding: 36px;");
        rows_->addWidget(empty);
    }
    rows_->addStretch(1);
    rows_->activate();
    // 第 2 步：等布局完成再恢复锚点；较旧刷新留下的延迟任务不能覆盖新一轮视图。
    QTimer::singleShot(0, this, [this, revision, preserve_position, anchor_id, anchor_y, old_position] {
        if (revision != display_revision_) return;
        auto* scroll = verticalScrollBar();
        if (!preserve_position) {
            scroll->setValue(scroll->maximum());
            return;
        }
        for (int i = 0; i < rows_->count(); ++i) {
            const auto* row = rows_->itemAt(i)->widget();
            if (row && anchor_id > 0 && row->property("messageId").toLongLong() == anchor_id) {
                scroll->setValue(scroll->value() + row->mapTo(viewport(), QPoint()).y() - anchor_y);
                return;
            }
        }
        scroll->setValue(old_position);
    });
}

// 返回未解析的正文，保留换行与 HTML 字符。
QString MessageView::toPlainText() const
{
    return plain_text_;
}
