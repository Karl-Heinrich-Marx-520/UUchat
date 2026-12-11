#ifndef LLMASSISTANT_H
#define LLMASSISTANT_H

#include "chatmessage.h"

#include <QObject>

class LlmClient;

// 将私聊消息变成用户可检查的上下文，并调用模型完成一种辅助任务。
class LlmAssistant final : public QObject
{
    Q_OBJECT

public:
    // 模型请求客户端由 QObject 子对象关系管理。
    explicit LlmAssistant(QObject* parent = nullptr);

    // 最近 20 条记录按聊天方向整理成纯文本，交给确认界面预览。
    QString context_preview(const QVector<ChatMessage>& messages, qint64 self_id) const;
    // 按选定任务提交已由用户检查的上下文。
    void assist(const QString& task, const QString& context);
    // 仅在当前客户端运行期间保存用户输入的 API Key。
    void set_api_key(const QString& api_key);
    // 按钮点击时判断是否需要向用户询问 API Key。
    bool has_api_key() const;
    // 供聊天页同步决定按钮是否可用。
    bool is_ready() const;

signals:
    void answer_received(const QString& task, const QString& answer);
    void request_failed(const QString& reason);

private:
    // 把界面任务名称映射为模型指令，限定输出为辅助建议。
    QString instruction_for(const QString& task) const;

    LlmClient* client_;
    QString active_task_;
};

#endif // LLMASSISTANT_H
