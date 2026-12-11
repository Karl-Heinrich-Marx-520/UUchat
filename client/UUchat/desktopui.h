#pragma once

#include <QColor>
#include <QIcon>
#include <QPixmap>
#include <QString>

class QToolButton;
class QWidget;

namespace desktop {

enum class Symbol { Chat, Contacts, Group, Search, Plus, Settings, Logout,
                    Smile, Image, File, History, More, Arrow, Check, Refresh };

// 用矢量绘制统一线条图标，避免依赖字体中的特殊符号或外部下载资源。
QIcon icon(Symbol symbol, const QColor& color = QColor("#667085"));

// 用户 ID 决定稳定配色，备注名决定头像文字；图片资源可在此处统一接入。
QPixmap avatar(qint64 id, const QString& name = {}, int size = 40);

// 创建带明确提示与无障碍名称的图标按钮，所有权属于 parent。
QToolButton* tool(Symbol symbol, const QString& tip, QWidget* parent);

// 客户端偏好存放在程序旁，开发时仍位于项目 .work 内，不保存密码或 Token。
QString preferences_path();

// 登录、主窗口及附属对话框共用一套浅色视觉规则。
QString stylesheet();

} // namespace desktop
