#include "llmclient.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSettings>
#include <QUrl>

// 初始化 OpenAI 兼容端点和模型配置；密钥不写入配置文件。
LlmClient::LlmClient(QObject* parent)
    : QObject(parent)
{
    QSettings settings(QCoreApplication::applicationDirPath() + "/config.ini", QSettings::IniFormat);
    endpoint_ = settings.value("LLM/endpoint", "https://api.openai.com/v1/chat/completions").toString();
    model_ = settings.value("LLM/model", "gpt-4o-mini").toString();
    api_key_ = qEnvironmentVariable("UUCHAT_LLM_API_KEY");
}

// 发送 system/user 两条消息，网络响应通过 reply 回调异步处理。
void LlmClient::request_assistance(const QString& instruction, const QString& context)
{
    QJsonArray messages;
    messages.append(QJsonObject{{"role", "system"}, {"content", instruction}});
    messages.append(QJsonObject{{"role", "user"}, {"content", context}});
    const QJsonObject body{{"model", model_}, {"messages", messages}, {"temperature", 0.4}};

    QNetworkRequest request{QUrl(endpoint_)};
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QByteArray("Bearer ") + api_key_.toUtf8());
    auto* reply = network_.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
    requesting_ = true;
    connect(reply, &QNetworkReply::finished, this, [this, reply] { handle_reply(reply); });
}

// 用户在界面输入的密钥仅保存在当前 LlmClient 对象中。
void LlmClient::set_api_key(const QString& api_key)
{
    api_key_ = api_key;
}

// 报告当前客户端进程是否已取得用户提供的密钥。
bool LlmClient::has_api_key() const
{
    return !api_key_.isEmpty();
}

// 端点和模型配置有效且没有在途请求时允许打开助手任务。
bool LlmClient::is_ready() const
{
    return !endpoint_.isEmpty() && !model_.isEmpty() && !requesting_;
}

// 将接口响应解出 choices[0].message.content，并在结束时释放 reply。
void LlmClient::handle_reply(QNetworkReply* reply)
{
    requesting_ = false;
    const auto payload = reply->readAll();
    const auto network_error = reply->error();
    const auto error_text = reply->errorString();
    reply->deleteLater();

    if (network_error != QNetworkReply::NoError) {
        emit request_failed(error_text + ": " + QString::fromUtf8(payload));
        return;
    }

    const auto document = QJsonDocument::fromJson(payload);
    const auto choices = document.object().value("choices").toArray();
    const auto answer = choices.isEmpty()
        ? QString()
        : choices.first().toObject().value("message").toObject().value("content").toString();
    if (answer.isEmpty()) {
        emit request_failed(tr("模型响应中没有可显示的助手文本。"));
        return;
    }
    emit request_finished(answer);
}
