#include "mux.h"
#include "crc32.h"
#include <cstring>

bool MuxChannel::send(mux::Type t, uint32_t stream, const uint8_t *data, uint32_t len, std::wstring *err)
{
    std::lock_guard<std::mutex> lk(wmtx_);
    std::vector<uint8_t>        frame(sizeof(mux::Header) + len);
    auto                       *h = reinterpret_cast<mux::Header *>(frame.data());
    h->magic                      = mux::kMagic;
    h->type                       = (uint8_t)t;
    h->flags                      = 0;
    h->version                    = mux::kVersion;
    h->stream                     = stream;
    h->seq                        = seqOut_++;
    h->len                        = len;
    h->crc                        = len ? crc32(data, len) : 0;
    if (len) {
        memcpy(frame.data() + sizeof(mux::Header), data, len);
    }
    return dev_.write(frame.data(), frame.size(), err);
}

int MuxChannel::recv(
        mux::Type *t, uint32_t *stream, std::vector<uint8_t> *payload, uint32_t timeoutMs, std::wstring *err)
{
    mux::Header h;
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
    *t      = (mux::Type)h.type;
    *stream = h.stream;
    return 1;
}
