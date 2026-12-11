#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace uuchat::chat::protocol {

using MessageId = std::uint16_t;

inline constexpr std::size_t kHeaderSize = 4;
inline constexpr std::size_t kMaxBodyLength = 1024;

// 连接控制帧由 Session 直接处理，不进入数据库业务队列。
inline constexpr MessageId kHeartbeatRequest = 2121;
inline constexpr MessageId kHeartbeatResponse = 2122;
// 在线查询和推送的 online 为 true / false / null，null 表示目录暂不可用。
inline constexpr MessageId kQueryOnlineRequest = 2131;
inline constexpr MessageId kQueryOnlineResponse = 2132;
inline constexpr MessageId kPeerPresenceChanged = 2133;

struct Frame {
    MessageId id;
    std::string body;
};

class ProtocolError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// 把一个业务消息编码为可直接交给 TCP 写操作的连续字节。
std::vector<char> encode_frame(MessageId id, std::string_view body);

// 按 ILV 边界从 TCP 字节流中逐帧取出完整消息。
class FrameDecoder final {
public:
    // 扩展尾部并返回可写空间；commit 前不能再次 prepare、取帧或移动/销毁解码器。
    std::span<char> prepare(std::size_t size);

    // 接收回调开始时提交实际字节数（不得超过 prepare 大小），错误回调也须提交。
    void commit(std::size_t bytes);

    // 仅在 commit 后取帧；数据不足时返回空值并保留残片。
    std::optional<Frame> try_pop();

    // 返回已确认但未取出的字节数，不包含 prepare 的可写尾部。
    std::size_t buffered_bytes() const noexcept;

private:
    std::vector<char> buffer_;
    std::optional<std::size_t> prepared_begin_;
};

} // namespace uuchat::chat::protocol
