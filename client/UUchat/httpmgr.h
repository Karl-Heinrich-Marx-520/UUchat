#ifndef HTTPMGR_H
#define HTTPMGR_H

#include "Singleton.h"
#include "global.h"

#include <QObject>
#include <QString>
#include <QUrl>
#include <QJsonObject>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>

// 单例 Http 管理器：负责发送 HTTP 请求并按模块分发回包信号
class Httpmgr : public QObject, public Singleton<Httpmgr>
{
    Q_OBJECT
    // Singleton<Httpmgr>::GetInstance() 内部会 static Httpmgr 实例化，
    // 构造函数是私有的，必须声明为友元才能访问
    friend class Singleton<Httpmgr>;

public:
    // path 为相对路径（如 "/get_varifycode"），内部拼接网关地址后再发请求
    void PostHttpReq(const QString& path, QJsonObject json, ReqId req_id, Modules mod);

private:
    Httpmgr();
    QNetworkAccessManager _manager;
    QString _gate_host;   // 网关服务器地址，从 config.ini 读取

private slots:
    void slot_http_finish(ReqId id, QString res, ErrorCodes err, Modules mod);

signals:
    void sig_http_finish(ReqId id, QString res, ErrorCodes err, Modules mod);
    void sig_reg_mod_finish(ReqId id, QString res, ErrorCodes err);
    void sig_login_mod_finish(ReqId id, QString res, ErrorCodes err);
};

#endif // HTTPMGR_H
