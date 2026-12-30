#pragma once
#include <cstdint>
#include <vector>
#include <string>
#include <mutex>
#include <random>
#include "deframer.h"
#include "device.h"

// Single-stream framing for the interactive shell transport (EasyServer/EasyClient).
namespace proto
{
constexpr uint32_t kMagic   = 0x55424C43u; // 'CLBU'
constexpr uint16_t kVersion = 2;

enum class Type : uint8_t {
    Hello  = 1, // handshake
    Data   = 2, // shell stdio stream bytes
    Bye    = 3, // orderly shutdown
    Ping   = 4,
    Pong   = 5,
    Exit   = 6, // server->client, payload = uint32 LE exit code
    Resize = 7, // client->server, payload = uint16 LE cols + uint16 LE rows
};

#pragma pack(push, 1)
struct Header {
    uint32_t magic;
    uint8_t  type;
    uint8_t  flags;
    uint16_t version;
    uint32_t seq;
    uint32_t len;
    uint32_t crc;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 20, "Header must be 20 bytes");

constexpr uint32_t kMaxPayload = 1u << 20;

// Hello payload: HelloInfo, then optionally the session id as uint32 LE. The
// client picks a random non-zero id and the server repeats it, so the client can
// tell its own session from what an earlier one left in the cable. An empty
// Hello = unknown peer; an id of 0 = peer does not know session ids.
enum : uint8_t {
    PLATFORM_UNKNOWN = 0,
    PLATFORM_WINDOWS = 1,
    PLATFORM_LINUX   = 2
};
enum : uint8_t {
    ROLE_UNKNOWN = 0,
    ROLE_SERVER  = 1,
    ROLE_CLIENT  = 2
};
enum : uint8_t {
    HELLO_VT   = 0x01,
    HELLO_UTF8 = 0x02
};
constexpr uint8_t kHelloAbi = 1;

#pragma pack(push, 1)
struct HelloInfo {
    uint8_t abi;      // kHelloAbi
    uint8_t platform; // PLATFORM_*
    uint8_t role;     // ROLE_*
    uint8_t flags;    // HELLO_* bitfield
};
#pragma pack(pop)

inline std::vector<uint8_t> makeHello(uint8_t platform, uint8_t role, uint32_t session)
{
    return {kHelloAbi,
            platform,
            role,
            HELLO_VT | HELLO_UTF8,
            (uint8_t)session,
            (uint8_t)(session >> 8),
            (uint8_t)(session >> 16),
            (uint8_t)(session >> 24)};
}

inline bool parseHello(const std::vector<uint8_t> &p, HelloInfo *out, uint32_t *session)
{
    if (p.size() < sizeof(HelloInfo) || p[0] != kHelloAbi) {
        return false;
    }
    *out     = HelloInfo{p[0], p[1], p[2], p[3]};
    *session = 0;
    if (p.size() >= 8) {
        *session = (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
    }
    return true;
}

inline uint32_t newSessionId()
{
    std::random_device rd;
    uint32_t           id = 0;
    while (id == 0) {
        id = rd();
    }
    return id;
}
} // namespace proto

// Byte-stream framing over a UsbDevice; resyncs on magic + CRC. send() is
// thread-safe (serializes writes); recv() must be called from a single thread.
class FrameChannel
{
  public:
    explicit FrameChannel(UsbDevice &dev)
            : dev_(dev),
              in_(proto::kMagic, proto::kVersion, proto::kMaxPayload)
    {
    }

    bool send(proto::Type    t,
              const uint8_t *data,
              uint32_t       len,
              std::wstring  *err,
              uint32_t       timeoutMs = UsbDevice::kWriteTimeoutMs);
    bool sendEmpty(proto::Type t, std::wstring *err)
    {
        return send(t, nullptr, 0, err);
    }

    // 1 = frame, 0 = timeout, -1 = error/closed.
    int recv(proto::Type *t, std::vector<uint8_t> *payload, uint32_t timeoutMs, std::wstring *err);

    // Something was received from another tool or protocol version since the last
    // call: says so in *why. Only for the thread that calls recv().
    bool newStranger(std::wstring *why)
    {
        if (!(in_.stranger() != reported_)) {
            return false;
        }
        reported_ = in_.stranger();
        *why      = reported_.explain(proto::kMagic, proto::kVersion);
        return true;
    }

  private:
    UsbDevice              &dev_;
    Deframer<proto::Header> in_;
    Stranger                reported_;
    std::mutex              wmtx_;
    uint32_t                seqOut_ = 0;
};
