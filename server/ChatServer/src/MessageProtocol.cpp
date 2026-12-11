#include "MessageProtocol.h"

#include <algorithm>
#include <cassert>

namespace uuchat::chat::protocol {

namespace {

// 向至少 2 字节的有效目标区写入大端序整数，不依赖本机字节序。
void write_u16(char* destination, MessageId value) {
    destination[0] = static_cast<char>((value >> 8) & 0xff);
    destination[1] = static_cast<char>(value & 0xff);
}

// 从至少 2 字节的有效输入区读出大端序整数，先转无符号避免符号扩展。
MessageId read_u16(const char* source) {
    const auto high = static_cast<unsigned char>(source[0]);
    const auto low = static_cast<unsigned char>(source[1]);
    return static_cast<MessageId>((high << 8) | low);
}

} // namespace

// 校验协议字段后生成连续帧；body 在本次调用中有效即可，内容会复制到结果。
std::vector<char> encode_frame(MessageId id, std::string_view body) {
    if (id == 0) {
        throw ProtocolError("message id must not be zero");
    }
    if (body.empty() || body.size() > kMaxBodyLength) {
        throw ProtocolError("message body length is outside the protocol limit");
    }

    std::vector<char> frame(kHeaderSize + body.size());
    write_u16(frame.data(), id);
    write_u16(frame.data() + 2, static_cast<MessageId>(body.size()));
    std::copy(body.begin(), body.end(), frame.begin() + kHeaderSize);
    return frame;
}

// 只有上一轮已提交才可扩展；resize 建立真实元素，返回旧有效数据之后的空间。
std::span<char> FrameDecoder::prepare(std::size_t size) {
    assert(!prepared_begin_.has_value());
    const auto begin = buffer_.size();
    buffer_.resize(begin + size);
    prepared_begin_ = begin;
    return std::span<char>(buffer_).subspan(begin, size);
}

// 回调已开始执行后才能收缩 vector；零字节提交同样结束本轮接收阶段。
void FrameDecoder::commit(std::size_t bytes) {
    assert(prepared_begin_.has_value());
    assert(bytes <= buffer_.size() - *prepared_begin_);
    buffer_.resize(*prepared_begin_ + bytes);
    prepared_begin_.reset();
}

// 在没有接收操作使用尾部时切帧；校验头后才允许按长度读取消息体。
std::optional<Frame> FrameDecoder::try_pop() {
    assert(!prepared_begin_.has_value());
    if (buffer_.size() < kHeaderSize) {
        return std::nullopt;
    }

    const auto id = read_u16(buffer_.data());
    const auto body_length = read_u16(buffer_.data() + 2);

    if (id == 0) {
        throw ProtocolError("message id must not be zero");
    }
    if (body_length == 0 || body_length > kMaxBodyLength) {
        throw ProtocolError("message body length is outside the protocol limit");
    }

    const auto frame_size = kHeaderSize + body_length;
    if (buffer_.size() < frame_size) {
        return std::nullopt;
    }

    Frame frame{
        id,
        std::string(buffer_.data() + kHeaderSize, body_length),
    };
    buffer_.erase(buffer_.begin(), buffer_.begin() + frame_size);
    return frame;
}

// 在 prepare 与 commit 之间仍只报告原有效前缀，不将预备空间算成数据。
std::size_t FrameDecoder::buffered_bytes() const noexcept {
    return prepared_begin_.value_or(buffer_.size());
}

} // namespace uuchat::chat::protocol
