#pragma once
#include <cstdint>
#include <vector>
#include <string>
#include "device.h"

// Single-stream framing for the interactive shell transport (EasyServer/EasyClient).
namespace proto {
constexpr uint32_t kMagic   = 0x55424C43u; // 'CLBU'
constexpr uint16_t kVersion = 1;

enum class Type : uint8_t {
    Hello = 1, // handshake
    Data  = 2, // shell stdio stream bytes
    Bye   = 3, // orderly shutdown
    Ping  = 4,
    Pong  = 5,
    Exit  = 6, // server->client, payload = uint32 LE exit code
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

// Hello payload (optional, back-compatible: an empty Hello = legacy/unknown peer).
enum : uint8_t { PLATFORM_UNKNOWN = 0, PLATFORM_WINDOWS = 1, PLATFORM_LINUX = 2 };
enum : uint8_t { ROLE_UNKNOWN = 0, ROLE_SERVER = 1, ROLE_CLIENT = 2 };
enum : uint8_t { HELLO_VT = 0x01, HELLO_UTF8 = 0x02 };
constexpr uint8_t kHelloAbi = 1;

#pragma pack(push, 1)
struct HelloInfo {
    uint8_t abi;      // kHelloAbi
    uint8_t platform; // PLATFORM_*
    uint8_t role;     // ROLE_*
    uint8_t flags;    // HELLO_* bitfield
};
#pragma pack(pop)

inline bool parseHello(const uint8_t* p, size_t n, HelloInfo* out) {
    if (n < sizeof(HelloInfo) || p[0] != kHelloAbi) return false;
    *out = *reinterpret_cast<const HelloInfo*>(p);
    return true;
}
} // namespace proto

// Byte-stream framing over a UsbDevice; resyncs on magic + CRC.
class FrameChannel {
public:
    explicit FrameChannel(UsbDevice& dev) : dev_(dev) {}

    bool send(proto::Type t, const uint8_t* data, uint32_t len, std::wstring* err);
    bool sendEmpty(proto::Type t, std::wstring* err) { return send(t, nullptr, 0, err); }

    // 1 = frame, 0 = timeout, -1 = error/closed.
    int  recv(proto::Type* t, std::vector<uint8_t>* payload, ULONG timeoutMs, std::wstring* err);
    void reset() { acc_.clear(); }

private:
    UsbDevice&            dev_;
    std::vector<uint8_t>  acc_;
    uint32_t              seqOut_ = 0;
};
