#include "httpmgr.h"

#include <QCoreApplication>
#include <QDebug>
#include <QSettings>

// 进程级 HTTP 管理器读取网关配置，按模块转发异步响应。
Httpmgr::Httpmgr() {
    connect(this, &Httpmgr::sig_http_finish, this, &Httpmgr::slot_http_finish);

    // 从 config.ini 读取网关服务器地址，读取失败时回退到默认值
    const auto config_path = QCoreApplication::applicationDirPath() + "/config.ini";
    QSettings settings(config_path, QSettings::IniFormat);
    const QString host = settings.value("GateServer/host", "localhost").toString();
    const QString port = settings.value("GateServer/port", "8080").toString();
    _gate_host = host + ":" + port;
}

// 请求在 Qt 事件循环中完成；登录超时或网络失败也会发出模块回包信号。
void Httpmgr::PostHttpReq(const QString& path, QJsonObject json, ReqId req_id, Modules mod)
{
    QByteArray data = QJsonDocument(json).toJson();
    const QUrl url = QUrl(QStringLiteral("http://") + _gate_host + path);
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setHeader(QNetworkRequest::ContentLengthHeader, QByteArray::number(data.length()));
    if (mod == Modules::LOGINMOD) {
        request.setTransferTimeout(5000);
    }

    QNetworkReply* reply = _manager.post(request, data);
    // Httpmgr 是进程级单例（静态存储期，程序结束前一直存活），
    // 这里直接捕获 this 是安全的，不再需要 shared_from_this
    QObject::connect(reply, &QNetworkReply::finished, this, [this, reply, req_id, mod]() {
        const QString res = QString::fromUtf8(reply->readAll());
        const bool has_http_status =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).isValid();

        // 只有连接失败才丢弃响应体；HTTP 400/404 等业务错误仍交给界面解析 JSON。
        if (reply->error() != QNetworkReply::NoError && !has_http_status) {
            qDebug() << reply->errorString();
            emit sig_http_finish(req_id, "", ErrorCodes::ERR_NETWORK, mod);
            reply->deleteLater();
            return;
        }

        emit sig_http_finish(req_id, res, ErrorCodes::SUCCESS, mod);
        reply->deleteLater();
    });
}

// HTTP 业务错误仍保留 JSON，分别交给注册页或登录页解释。
void Httpmgr::slot_http_finish(ReqId id, QString res, ErrorCodes err, Modules mod)
{
    if (mod == Modules::REGISTERMOD) {
        emit sig_reg_mod_finish(id, res, err);
    } else if (mod == Modules::LOGINMOD) {
        emit sig_login_mod_finish(id, res, err);
    } else {
        qDebug() << "待补充";
    }
}
