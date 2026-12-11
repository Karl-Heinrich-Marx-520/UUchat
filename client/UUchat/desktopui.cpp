#include "desktopui.h"

#include <QCoreApplication>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QToolButton>

namespace desktop {

// 在 24×24 逻辑坐标中绘图，高分辨率像素图保证缩放后边缘清晰。
QIcon icon(Symbol symbol, const QColor& color)
{
    QPixmap pixmap(48, 48);
    pixmap.setDevicePixelRatio(2);
    pixmap.fill(Qt::transparent);
    QPainter p(&pixmap);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(color, 1.65, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    switch (symbol) {
    case Symbol::Chat: {
        QPainterPath path;
        path.moveTo(6, 4); path.lineTo(18, 4);
        path.quadTo(21, 4, 21, 7); path.lineTo(21, 14);
        path.quadTo(21, 17, 18, 17); path.lineTo(11, 17);
        path.lineTo(6, 21); path.lineTo(6, 17);
        path.quadTo(3, 17, 3, 14); path.lineTo(3, 7);
        path.quadTo(3, 4, 6, 4); p.drawPath(path);
        p.drawLine(8, 9, 16, 9); p.drawLine(8, 13, 13, 13);
        break;
    }
    case Symbol::Contacts:
        p.drawEllipse(QPointF(10, 8), 3.4, 3.4);
        p.drawArc(QRectF(3, 12, 14, 12), 0, 180 * 16);
        p.drawLine(18, 7, 22, 7); p.drawLine(18, 11, 22, 11);
        p.drawLine(19, 15, 22, 15); break;
    case Symbol::Group:
        p.drawEllipse(QPointF(12, 7), 3, 3);
        p.drawEllipse(QPointF(4.5, 10), 2, 2);
        p.drawEllipse(QPointF(19.5, 10), 2, 2);
        p.drawArc(QRectF(6, 12, 12, 13), 0, 180 * 16);
        p.drawArc(QRectF(0, 14, 8, 9), 30 * 16, 140 * 16);
        p.drawArc(QRectF(16, 14, 8, 9), 10 * 16, 140 * 16); break;
    case Symbol::Search:
        p.drawEllipse(QRectF(4, 3, 12, 12)); p.drawLine(15, 15, 21, 21); break;
    case Symbol::Plus:
        p.drawLine(12, 5, 12, 19); p.drawLine(5, 12, 19, 12); break;
    case Symbol::Settings:
        p.drawEllipse(QPointF(12, 12), 6.5, 6.5);
        p.drawEllipse(QPointF(12, 12), 2.2, 2.2);
        for (int i = 0; i < 8; ++i) {
            p.save(); p.translate(12, 12); p.rotate(i * 45);
            p.drawLine(0, -7, 0, -10); p.restore();
        }
        break;
    case Symbol::Logout:
        p.drawLine(10, 4, 4, 4); p.drawLine(4, 4, 4, 20);
        p.drawLine(4, 20, 10, 20); p.drawLine(10, 12, 21, 12);
        p.drawLine(17, 8, 21, 12); p.drawLine(17, 16, 21, 12); break;
    case Symbol::Smile:
        p.drawEllipse(QRectF(3, 3, 18, 18));
        p.drawPoint(8, 9); p.drawPoint(16, 9);
        p.drawArc(QRectF(7, 9, 10, 8), 200 * 16, 140 * 16); break;
    case Symbol::Image:
        p.drawRoundedRect(QRectF(3, 4, 18, 16), 2, 2);
        p.drawEllipse(QPointF(8, 9), 1.5, 1.5);
        p.drawPolyline(QPolygonF{QPointF(4, 18), QPointF(10, 12),
                                QPointF(13, 15), QPointF(17, 10), QPointF(21, 14)}); break;
    case Symbol::File:
        p.drawRoundedRect(QRectF(3, 7, 18, 13), 2, 2);
        p.drawPolyline(QPolygonF{QPointF(3, 8), QPointF(3, 4), QPointF(10, 4),
                                QPointF(13, 7)}); break;
    case Symbol::History:
        p.drawArc(QRectF(4, 4, 16, 16), 35 * 16, 300 * 16);
        p.drawPolyline(QPolygonF{QPointF(3, 3), QPointF(3, 9), QPointF(8, 9)});
        p.drawLine(12, 8, 12, 12); p.drawLine(12, 12, 16, 14); break;
    case Symbol::Refresh:
        p.drawArc(QRectF(4, 4, 16, 16), 45 * 16, 290 * 16);
        p.drawPolyline(QPolygonF{QPointF(20, 3), QPointF(20, 9), QPointF(14, 9)}); break;
    case Symbol::More:
        p.setBrush(color);
        for (int x : {5, 12, 19}) p.drawEllipse(QPointF(x, 12), 1, 1);
        break;
    case Symbol::Arrow:
        p.drawLine(5, 12, 20, 12);
        p.drawLine(15, 7, 20, 12); p.drawLine(15, 17, 20, 12); break;
    case Symbol::Check:
        p.drawPolyline(QPolygonF{QPointF(5, 12), QPointF(10, 17), QPointF(20, 6)}); break;
    }
    return QIcon(pixmap);
}

// 生成圆角渐变头像，真实用户图片接入前保持不同用户的可辨识性。
QPixmap avatar(qint64 id, const QString& name, int size)
{
    static const QColor colors[] = {"#3298ed", "#8d7be8", "#31b9ad", "#ee9c5d", "#de7eaa"};
    const auto color = colors[static_cast<quint64>(id) % 5];
    QPixmap result(size * 2, size * 2);
    result.setDevicePixelRatio(2);
    result.fill(Qt::transparent);
    QPainter p(&result);
    p.setRenderHint(QPainter::Antialiasing);
    QLinearGradient gradient(0, 0, size, size);
    gradient.setColorAt(0, color.lighter(118));
    gradient.setColorAt(1, color);
    p.setPen(Qt::NoPen); p.setBrush(gradient);
    p.drawRoundedRect(QRectF(0, 0, size, size), size * .31, size * .31);
    p.setPen(Qt::white);
    QFont font("Microsoft YaHei");
    font.setPixelSize(size * .40); font.setBold(true); p.setFont(font);
    p.drawText(QRect(0, 0, size, size), Qt::AlignCenter,
               name.isEmpty() ? QString::number(id).right(2) : name.left(1).toUpper());
    return result;
}

// 工具栏图标统一尺寸，hover 与按下样式由全局样式表负责。
QToolButton* tool(Symbol symbol, const QString& tip, QWidget* parent)
{
    auto* button = new QToolButton(parent);
    button->setIcon(icon(symbol));
    button->setIconSize(QSize(22, 22));
    button->setFixedSize(34, 34);
    button->setToolTip(tip);
    button->setAccessibleName(tip);
    button->setCursor(Qt::PointingHandCursor);
    return button;
}

// 独立偏好文件避免与服务器地址 config.ini 混用。
QString preferences_path()
{
    return QCoreApplication::applicationDirPath() + "/client-preferences.ini";
}

// 集中控制留白、层级与交互状态，业务页面不再各自堆一套颜色。
QString stylesheet()
{
    return QStringLiteral(R"(
QMainWindow, QDialog { background: #ffffff; }
QWidget { color: #242b3a; font-family: "Microsoft YaHei"; font-size: 10pt; }
QLabel { background: transparent; border: none; }
QLabel#pageTitle { font-size: 23px; font-weight: 600; }
QLabel#sectionTitle { font-size: 17px; font-weight: 600; }
QLabel#mutedLabel, QLabel#messageFeedback { color: #8992a2; font-size: 11px; }
QFrame#navigation { background: #eaf0f8; border-right: 1px solid #e3e9f2; }
QWidget#conversationPanel { background: #fafbfd; border-right: 1px solid #e9edf3; }
QWidget#chatHeader { background: #f7f9fc; border-bottom: 1px solid #e9edf3; }
QWidget#composerPanel { background: white; border-top: 1px solid #e7ebf2; }
QLabel#emptyTitle { font-size: 22px; color: #66758b; font-weight: 600; }
QLabel#emptyDetail { color: #9aa4b4; }
QLineEdit { background: #f0f3f8; border: 1px solid transparent; border-radius: 7px; padding: 9px 11px; selection-background-color: #b8dfff; }
QLineEdit:focus { background: #fff; border-color: #80c6ff; }
QPushButton { background: #f0f4f9; border: 1px solid #e4eaf2; border-radius: 6px; padding: 9px 16px; }
QPushButton:hover { background: #e5f1ff; border-color: #bedcff; }
QPushButton#primaryButton, QPushButton#sendMessage, QPushButton#btnLogin, QPushButton#btnOk { background: #0099ff; border: none; color: white; }
QPushButton#primaryButton:hover, QPushButton#sendMessage:hover, QPushButton#btnLogin:hover, QPushButton#btnOk:hover { background: #168aeb; }
QPushButton:disabled { background: #f1f3f7; color: #b1b8c5; border-color: #edf0f5; }
QPushButton#sendMessage:disabled { background: #c6e6ff; color: white; }
QToolButton { border: none; border-radius: 7px; background: transparent; padding: 4px; }
QToolButton:hover { background: #e6edf7; }
QToolButton::menu-indicator { image: none; width: 0px; }
QToolButton:checked { background: #d6eaff; }
QToolButton:disabled { color: #c0c7d3; }
QPushButton[nav="true"] { background: transparent; border: none; padding: 0; border-radius: 12px; }
QPushButton[nav="true"]:hover { background: #dde7f4; }
QPushButton[nav="true"]:checked { background: #d2e7ff; }
QListWidget { background: transparent; border: none; outline: none; }
QListWidget::item { border: none; }
QListWidget#contactList::item { border-radius: 8px; padding: 8px; margin: 2px; }
QListWidget#contactList::item:selected { background: #e1eeff; color: #273348; }
QListWidget#contactList::item:hover { background: #eef4fd; }
QPlainTextEdit { background: white; border: none; padding: 6px; selection-background-color: #b8dfff; }
QScrollArea { border: none; background: #f5f7fb; }
QScrollBar:vertical { background: transparent; width: 6px; margin: 2px; }
QScrollBar::handle:vertical { background: #ccd4e0; border-radius: 3px; min-height: 30px; }
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }
QSplitter::handle { background: #e9edf3; width: 1px; }
QFrame#card { background: white; border: 1px solid #e7ecf3; border-radius: 12px; }
QComboBox, QSpinBox { background: #f5f7fb; border: 1px solid #e3e9f1; border-radius: 6px; padding: 7px 10px; min-height: 20px; }
QCheckBox { spacing: 9px; }
QCheckBox::indicator { width: 17px; height: 17px; }
QMenu { background: white; border: 1px solid #e3e9f2; padding: 6px; }
QMenu::item { padding: 8px 22px; border-radius: 4px; }
QMenu::item:selected { background: #e7f3ff; color: #0086e6; }
QToolTip { color: #39465d; background: white; border: 1px solid #dce4ef; padding: 6px; }
)");
}
} // namespace desktop
