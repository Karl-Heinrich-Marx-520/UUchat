#pragma once

#include "chatmessage.h"

#include <QScrollArea>
#include <QStyledItemDelegate>

class QVBoxLayout;

// 列表只存会话键和摘要，统一绘制头像、未读数和选中背景。
class ConversationDelegate final : public QStyledItemDelegate
{
public:
    enum Role { Peer = Qt::UserRole, Name, Preview, Unread, Time, Pinned, LastMessageId };

    // 委托生命周期归属于会话列表。
    explicit ConversationDelegate(QObject* parent);
    // 单行按固定节奏布局，长标题与摘要以省略号截断。
    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override;
    // 宽度由列表决定，行高保持一致。
    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override;
};

// 真实 QWidget 消息气泡；数据由 ChatPage 拥有，视图只保留当前展示。
class MessageView final : public QScrollArea
{
    Q_OBJECT
public:
    // 滚动内容由本对象拥有，正文 QLabel 使用 PlainText 和自动换行。
    explicit MessageView(QWidget* parent = nullptr);
    // 过滤仅影响展示；补入历史时可保持顶部可见消息的位置，不修改业务数据。
    void display(const QVector<ChatMessage>& messages, qint64 self_id,
                 const QString& peer_name, int font_size, const QString& filter = {},
                 bool preserve_position = false);
    // 供复制、无障碍与客户端验收读取当前内容。
    QString toPlainText() const;

private:
    QWidget* content_;
    QVBoxLayout* rows_;
    QString plain_text_;
    quint64 display_revision_ = 0;
};
