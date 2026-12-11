// 本文件依赖 assert 验证行为，Release 也必须执行；只影响这个测试翻译单元。
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "MessageProtocol.h"

#include <algorithm>
#include <cassert>
#include <string>
#include <string_view>
#include <vector>

using uuchat::chat::protocol::FrameDecoder;
using uuchat::chat::protocol::ProtocolError;
using uuchat::chat::protocol::encode_frame;

namespace {

// 模拟接收端直接填写 prepare 返回的尾部，提交后才能取帧。
void receive_bytes(FrameDecoder& decoder, std::string_view bytes) {
    auto writable = decoder.prepare(bytes.size());
    std::copy(bytes.begin(), bytes.end(), writable.begin());
    decoder.commit(bytes.size());
}

// 验证当前调用明确触发协议拒绝，不把其他异常当作预期结果。
void expect_protocol_error(auto&& operation) {
    bool threw = false;
    try {
        operation();
    } catch (const ProtocolError&) {
        threw = true;
    }
    assert(threw);
}

// 用固定字节检查封包，避免仅靠编解码互相抵消错误。
void test_encode_uses_network_byte_order() {
    const auto frame = encode_frame(1001, "hi");
    const std::vector<char> expected{
        static_cast<char>(0x03), static_cast<char>(0xe9),
        static_cast<char>(0x00), static_cast<char>(0x02),
        'h', 'i',
    };
    assert(frame == expected);
}

// 头和体分别跨接收批次，未完整时保留前缀，完整后验证内容并消费。
void test_decoder_keeps_partial_header_and_body() {
    const auto frame = encode_frame(1001, "hello");
    FrameDecoder decoder;

    receive_bytes(decoder, std::string_view(frame.data(), 2));
    assert(!decoder.try_pop());
    assert(decoder.buffered_bytes() == 2);

    receive_bytes(decoder, std::string_view(frame.data() + 2, 3));
    assert(!decoder.try_pop());
    assert(decoder.buffered_bytes() == 5);

    receive_bytes(decoder, std::string_view(frame.data() + 5, frame.size() - 5));
    const auto message = decoder.try_pop();
    assert(message.has_value());
    assert(message->id == 1001);
    assert(message->body == "hello");
    assert(decoder.buffered_bytes() == 0);
}

// 单批输入包含两个完整帧，逐帧取出时必须保留后续帧。
void test_decoder_extracts_coalesced_frames() {
    const auto first = encode_frame(1001, "one");
    const auto second = encode_frame(1002, "two");
    std::string bytes(first.begin(), first.end());
    bytes.append(second.begin(), second.end());

    FrameDecoder decoder;
    receive_bytes(decoder, bytes);

    const auto first_message = decoder.try_pop();
    const auto second_message = decoder.try_pop();
    assert(first_message.has_value());
    assert(second_message.has_value());
    assert(first_message->id == 1001);
    assert(first_message->body == "one");
    assert(second_message->id == 1002);
    assert(second_message->body == "two");
    assert(!decoder.try_pop());
}

// 复现已有 6 字节、预备 1024 字节、实际收到 3 字节；多余尾部不能参与解析。
void test_prepare_preserves_prefix_and_commit_discards_unused_tail() {
    const auto frame = encode_frame(1001, "hello");
    FrameDecoder decoder;
    receive_bytes(decoder, std::string_view(frame.data(), 6));
    assert(!decoder.try_pop());

    auto writable = decoder.prepare(1024);
    assert(writable.size() == 1024);
    assert(decoder.buffered_bytes() == 6);
    std::fill(writable.begin(), writable.end(), 'x');
    std::copy(frame.begin() + 6, frame.end(), writable.begin());
    decoder.commit(3);

    assert(decoder.buffered_bytes() == 9);
    const auto message = decoder.try_pop();
    assert(message.has_value());
    assert(message->id == 1001);
    assert(message->body == "hello");
    assert(decoder.buffered_bytes() == 0);
    assert(!decoder.try_pop());
}

// 空接收和半帧后零字节接收都需恢复有效长度，不能误读 resize 补出的零。
void test_zero_byte_commit_preserves_only_confirmed_data() {
    FrameDecoder decoder;
    decoder.prepare(1024);
    assert(decoder.buffered_bytes() == 0);
    decoder.commit(0);
    assert(!decoder.try_pop());

    const auto frame = encode_frame(1001, "hello");
    receive_bytes(decoder, std::string_view(frame.data(), 6));
    decoder.prepare(1024);
    assert(decoder.buffered_bytes() == 6);
    decoder.commit(0);
    assert(decoder.buffered_bytes() == 6);
    assert(!decoder.try_pop());

    receive_bytes(decoder, std::string_view(frame.data() + 6, 3));
    const auto message = decoder.try_pop();
    assert(message.has_value());
    assert(message->body == "hello");
    assert(decoder.buffered_bytes() == 0);
}

// 封包和解包沿用既有 ID/长度限制，prepare/commit 不改变协议契约。
void test_decoder_rejects_invalid_lengths_and_ids() {
    expect_protocol_error([] { encode_frame(0, "body"); });
    expect_protocol_error([] { encode_frame(1, ""); });
    expect_protocol_error([] { encode_frame(1, std::string(1025, 'x')); });

    FrameDecoder zero_id_decoder;
    receive_bytes(zero_id_decoder, std::string{"\x00\x00\x00\x01", 4});
    expect_protocol_error([&] { zero_id_decoder.try_pop(); });

    FrameDecoder zero_length_decoder;
    receive_bytes(zero_length_decoder, std::string{"\x00\x01\x00\x00", 4});
    expect_protocol_error([&] { zero_length_decoder.try_pop(); });

    FrameDecoder oversized_decoder;
    receive_bytes(oversized_decoder, std::string{"\x00\x01\x04\x01", 4});
    expect_protocol_error([&] { oversized_decoder.try_pop(); });
}

} // namespace

// 依次运行现有协议行为和本轮接收缓冲区回归检查。
int main() {
    test_encode_uses_network_byte_order();
    test_decoder_keeps_partial_header_and_body();
    test_decoder_extracts_coalesced_frames();
    test_prepare_preserves_prefix_and_commit_discards_unused_tail();
    test_zero_byte_commit_preserves_only_confirmed_data();
    test_decoder_rejects_invalid_lengths_and_ids();
    return 0;
}
