#include "logindialog.h"
#include "desktopui.h"

#include <QApplication>

// 应用统一采用浅色主题与字体，窗口只负责自身布局和业务。
int main(int argc, char *argv[])
{
    QApplication a(argc, argv);
    a.setStyleSheet(desktop::stylesheet());
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/res/icons/icon.ico")));
    LoginDialog w;
    w.show();
    return QCoreApplication::exec();
}
