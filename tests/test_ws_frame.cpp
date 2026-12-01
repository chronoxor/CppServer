//
// WebSocket received frame length and message size limit tests
//

#include "test.h"

#include "server/ws/ws.h"

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace CppServer::WS;

namespace {

using Bytes = std::vector<uint8_t>;

enum class FrameKind { Data, Ping, Pong, Close };

struct ReceivedFrame
{
    FrameKind kind;
    Bytes payload;

    bool operator==(const ReceivedFrame& other) const { return (kind == other.kind) && (payload == other.payload); }
};

// WebSocket frame parser without any network: records every callback
class TestWebSocket : public WebSocket
{
public:
    void Feed(const Bytes& data) { PrepareReceiveFrame(data.data(), data.size()); }
    void SetMaxMessageSize(size_t size) { SetupWSMaxMessageSize(size); }
    size_t ReceiveBufferCapacity() const { return _ws_receive_frame_buffer.capacity() + _ws_receive_final_buffer.capacity(); }
    void Reset() { ClearWSBuffers(); }

    std::vector<ReceivedFrame> frames;
    std::vector<int> errors;

protected:
    void onWSReceived(const void* buffer, size_t size) override { Record(FrameKind::Data, buffer, size); }
    void onWSPing(const void* buffer, size_t size) override { Record(FrameKind::Ping, buffer, size); }
    void onWSPong(const void* buffer, size_t size) override { Record(FrameKind::Pong, buffer, size); }
    void onWSClose(const void* buffer, size_t size, int status) override { Record(FrameKind::Close, buffer, size); }
    void onWSFrameError(int status, const std::string& message) override { errors.push_back(status); }

private:
    void Record(FrameKind kind, const void* buffer, size_t size)
    {
        const uint8_t* data = (const uint8_t*)buffer;
        frames.push_back({ kind, Bytes(data, data + size) });
    }
};

const uint8_t mask_key[4] = { 0x11, 0x22, 0x33, 0x44 };

// Frame header with the given first byte, mask flag and declared payload length
Bytes MakeHeader(uint8_t first_byte, bool mask, uint64_t length, bool force_64bit = false)
{
    Bytes header;
    header.push_back(first_byte);
    const uint8_t mask_bit = mask ? 0x80 : 0x00;
    if ((length <= 125) && !force_64bit)
        header.push_back(mask_bit | (uint8_t)length);
    else if ((length <= 0xFFFF) && !force_64bit)
    {
        header.push_back(mask_bit | 126);
        header.push_back((uint8_t)(length >> 8));
        header.push_back((uint8_t)length);
    }
    else
    {
        header.push_back(mask_bit | 127);
        for (int i = 7; i >= 0; --i)
            header.push_back((uint8_t)(length >> (8 * i)));
    }
    if (mask)
        header.insert(header.end(), mask_key, mask_key + 4);
    return header;
}

// Complete frame: header and the payload (masked if requested)
Bytes MakeFrame(uint8_t first_byte, bool mask, const Bytes& payload, bool force_64bit = false)
{
    Bytes frame = MakeHeader(first_byte, mask, payload.size(), force_64bit);
    for (size_t i = 0; i < payload.size(); ++i)
        frame.push_back(mask ? (payload[i] ^ mask_key[i % 4]) : payload[i]);
    return frame;
}

Bytes MakePayload(size_t size)
{
    Bytes payload(size);
    for (size_t i = 0; i < size; ++i)
        payload[i] = (uint8_t)(i * 31 + 7);
    return payload;
}

} // namespace

TEST_CASE("WebSocket frame: valid frames are received", "[CppServer][WebSocket]")
{
    for (bool mask : { true, false })
    {
        for (size_t size : { 0, 1, 125, 126, 65535, 65536, 70000 })
        {
            TestWebSocket ws;
            const Bytes payload = MakePayload(size);
            ws.Feed(MakeFrame(WebSocket::WS_FIN | WebSocket::WS_BINARY, mask, payload));
            REQUIRE(ws.errors.empty());
            REQUIRE(ws.frames == std::vector<ReceivedFrame>{ { FrameKind::Data, payload } });
        }
    }
}

TEST_CASE("WebSocket frame: 64-bit length form of a small payload is received", "[CppServer][WebSocket]")
{
    TestWebSocket ws;
    const Bytes payload = MakePayload(100);
    ws.Feed(MakeFrame(WebSocket::WS_FIN | WebSocket::WS_TEXT, true, payload, true));
    REQUIRE(ws.errors.empty());
    REQUIRE(ws.frames == std::vector<ReceivedFrame>{ { FrameKind::Data, payload } });
}

TEST_CASE("WebSocket frame: fragmented message and control frames are received", "[CppServer][WebSocket]")
{
    TestWebSocket ws;
    const Bytes part1 = MakePayload(10);
    const Bytes part2 = MakePayload(20);
    const Bytes ping = MakePayload(5);
    ws.Feed(MakeFrame(WebSocket::WS_TEXT, true, part1));
    ws.Feed(MakeFrame(WebSocket::WS_FIN, true, part2));
    ws.Feed(MakeFrame(WebSocket::WS_FIN | WebSocket::WS_PING, true, ping));
    Bytes message = part1;
    message.insert(message.end(), part2.begin(), part2.end());
    REQUIRE(ws.errors.empty());
    REQUIRE(ws.frames == std::vector<ReceivedFrame>{ { FrameKind::Data, message }, { FrameKind::Ping, ping } });
}

TEST_CASE("WebSocket frame: 64-bit length with the most significant bit set is rejected", "[CppServer][WebSocket]")
{
    for (uint64_t length : { std::numeric_limits<uint64_t>::max() - 13, uint64_t{1} << 63 })
    {
        TestWebSocket ws;
        Bytes frame = MakeHeader(WebSocket::WS_FIN | WebSocket::WS_BINARY, true, length);
        frame.push_back(0x41);
        ws.Feed(frame);
        REQUIRE(ws.errors == std::vector<int>{ WebSocket::WS_STATUS_PROTOCOL_ERROR });
        REQUIRE(ws.frames.empty());
    }
}

TEST_CASE("WebSocket frame: payload above the message size limit is rejected", "[CppServer][WebSocket]")
{
    SECTION("Default limit")
    {
        TestWebSocket ws;
        REQUIRE(ws.ws_max_message_size() == WebSocket::WS_DEFAULT_MAX_MESSAGE_SIZE);
        ws.Feed(MakeHeader(WebSocket::WS_FIN | WebSocket::WS_BINARY, true, uint64_t{WebSocket::WS_DEFAULT_MAX_MESSAGE_SIZE} + 1));
        REQUIRE(ws.errors == std::vector<int>{ WebSocket::WS_STATUS_MESSAGE_TOO_BIG });
    }
    SECTION("Configured limit, 16-bit length")
    {
        TestWebSocket ws;
        ws.SetMaxMessageSize(1024);
        const Bytes payload = MakePayload(1024);
        ws.Feed(MakeFrame(WebSocket::WS_FIN | WebSocket::WS_BINARY, true, payload));
        REQUIRE(ws.errors.empty());
        REQUIRE(ws.frames == std::vector<ReceivedFrame>{ { FrameKind::Data, payload } });
        ws.Feed(MakeFrame(WebSocket::WS_FIN | WebSocket::WS_BINARY, true, MakePayload(1025)));
        REQUIRE(ws.errors == std::vector<int>{ WebSocket::WS_STATUS_MESSAGE_TOO_BIG });
    }
    SECTION("Configured limit, fragmented message")
    {
        TestWebSocket ws;
        ws.SetMaxMessageSize(1024);
        ws.Feed(MakeFrame(WebSocket::WS_BINARY, true, MakePayload(1000)));
        ws.Feed(MakeFrame(0x00, true, MakePayload(25)));
        REQUIRE(ws.errors == std::vector<int>{ WebSocket::WS_STATUS_MESSAGE_TOO_BIG });
        REQUIRE(ws.frames.empty());
    }
}

TEST_CASE("WebSocket frame: declared length does not allocate memory up front", "[CppServer][WebSocket]")
{
    TestWebSocket ws;
    Bytes data = MakeHeader(WebSocket::WS_FIN | WebSocket::WS_BINARY, true, uint64_t{WebSocket::WS_DEFAULT_MAX_MESSAGE_SIZE});
    const Bytes part = MakePayload(100);
    data.insert(data.end(), part.begin(), part.end());
    ws.Feed(data);
    REQUIRE(ws.errors.empty());
    REQUIRE(ws.frames.empty());
    REQUIRE(ws.ReceiveBufferCapacity() < 64 * 1024);
}

TEST_CASE("WebSocket frame: data after a rejected frame is ignored until the buffers are cleared", "[CppServer][WebSocket]")
{
    TestWebSocket ws;
    Bytes data = MakeHeader(WebSocket::WS_FIN | WebSocket::WS_BINARY, true, uint64_t{1} << 63);
    const Bytes valid = MakeFrame(WebSocket::WS_FIN | WebSocket::WS_BINARY, true, MakePayload(10));
    data.insert(data.end(), valid.begin(), valid.end());
    ws.Feed(data);
    ws.Feed(valid);
    REQUIRE(ws.errors == std::vector<int>{ WebSocket::WS_STATUS_PROTOCOL_ERROR });
    REQUIRE(ws.frames.empty());
    REQUIRE(ws.RequiredReceiveFrameSize() == 0);

    ws.Reset();
    ws.Feed(valid);
    REQUIRE(ws.frames == std::vector<ReceivedFrame>{ { FrameKind::Data, MakePayload(10) } });
}
