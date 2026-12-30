#pragma once
#include <cstdint>
#include <vector>
#include <mutex>
#include <string>
#include "deframer.h"
#include "device.h"

namespace mux
{
constexpr uint32_t kMagic   = 0x4E555443u; // 'CTUN'
constexpr uint16_t kVersion = 3;

enum class Type : uint8_t {
    Hello    = 1,
    Open     = 2, // client->server: payload = u16 port + host ascii
    OpenAck  = 3, // server->client: payload = 1 byte status (1=ok,0=fail)
    Data     = 4,
    Close    = 5,
    Ping     = 6,
    Pong     = 7,
    IpPacket = 8, // l3 mode: payload = one raw IP packet (stream unused, 0)
};

#pragma pack(push, 1)
struct Header {
    uint32_t magic;
    uint8_t  type;
    uint8_t  flags;
    uint16_t version;
    uint32_t stream;
    uint32_t seq;
    uint32_t len;
    uint32_t crc;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 24, "Header must be 24 bytes");

constexpr uint32_t kMaxPayload = 1u << 20;
} // namespace mux

// Multiplexed framed channel over one UsbDevice. send() is thread-safe
// (serializes writes); recv() must be called from a single reader thread.
class MuxChannel
{
  public:
    explicit MuxChannel(UsbDevice &dev)
            : dev_(dev),
              in_(mux::kMagic, mux::kVersion, mux::kMaxPayload)
    {
    }

    bool send(mux::Type t, uint32_t stream, const uint8_t *data, uint32_t len, std::wstring *err);
    bool sendEmpty(mux::Type t, uint32_t stream, std::wstring *err)
    {
        return send(t, stream, nullptr, 0, err);
    }

    // 1 = frame, 0 = timeout, -1 = error/closed.
    int recv(mux::Type *t, uint32_t *stream, std::vector<uint8_t> *payload, uint32_t timeoutMs, std::wstring *err);

    // Something was received from another tool or protocol version since the last
    // call: says so in *why. Only for the thread that calls recv().
    bool newStranger(std::wstring *why)
    {
        if (!(in_.stranger() != reported_)) {
            return false;
        }
        reported_ = in_.stranger();
        *why      = reported_.explain(mux::kMagic, mux::kVersion);
        return true;
    }

    // Runs fn (close or reopen the device) while no send() is in progress. Only
    // for the thread that calls recv().
    template <typename Fn> auto exclusive(Fn fn)
    {
        std::lock_guard<std::mutex> lk(wmtx_);
        in_.clear();
        return fn();
    }

  private:
    UsbDevice            &dev_;
    Deframer<mux::Header> in_;
    Stranger              reported_;
    std::mutex            wmtx_;
    uint32_t              seqOut_ = 0;
};
