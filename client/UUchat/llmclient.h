#ifndef LLMCLIENT_H
#define LLMCLIENT_H

#include <QObject>
#include <QNetworkAccessManager>

class QNetworkReply;

// 通过 OpenAI 兼容的 Chat Completions 接口异步请求模型。
class LlmClient final : public QObject
{
    Q_OBJECT

public:
    // 从 config.ini 读取服务地址和模型名，从环境变量读取密钥。
    explicit LlmClient(QObject* parent = nullptr);

    // 提交一段用户已检查过的私聊辅助请求；结果通过信号返回。
    void request_assistance(const QString& instruction, const QString& context);
    // 在本次客户端运行期间保存用户输入的密钥，不写入配置或磁盘。
    void set_api_key(const QString& api_key);
    // 表示当前内存中是否有可用密钥。
    bool has_api_key() const;
    // 仅当接口配置有效且当前没有请求时允许发起调用。
    bool is_ready() const;

signals:
    void request_finished(const QString& answer);
    void request_failed(const QString& reason);

private:
    // 读取完整响应并转换为助手文本，网络或接口错误只在此边界反馈。
    void handle_reply(QNetworkReply* reply);

    QNetworkAccessManager network_;
    QString endpoint_;
    QString model_;
    QString api_key_;
    bool requesting_ = false;
};

#endif // LLMCLIENT_H
