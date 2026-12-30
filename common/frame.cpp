#include "frame.h"
#include "crc32.h"
#include <cstring>

bool FrameChannel::send(proto::Type t, const uint8_t *data, uint32_t len, std::wstring *err, uint32_t timeoutMs)
{
    std::lock_guard<std::mutex> lk(wmtx_);
    std::vector<uint8_t>        frame(sizeof(proto::Header) + len);
    auto                       *h = reinterpret_cast<proto::Header *>(frame.data());
    h->magic                      = proto::kMagic;
    h->type                       = (uint8_t)t;
    h->flags                      = 0;
    h->version                    = proto::kVersion;
    h->seq                        = seqOut_++;
    h->len                        = len;
    h->crc                        = len ? crc32(data, len) : 0;
    if (len) {
        memcpy(frame.data() + sizeof(proto::Header), data, len);
    }
    return dev_.write(frame.data(), frame.size(), err, timeoutMs);
}

int FrameChannel::recv(proto::Type *t, std::vector<uint8_t> *payload, uint32_t timeoutMs, std::wstring *err)
{
    proto::Header h;
    while (!in_.next(&h, payload)) {
        uint8_t buf[65536];
        int     n = dev_.read(buf, sizeof(buf), timeoutMs, err);
        if (n < 0) {
            return -1;
        }
        if (n == 0 && !in_.skipTruncated()) {
            return 0;
        }
        in_.append(buf, (size_t)n);
    }
    *t = (proto::Type)h.type;
    return 1;
}
