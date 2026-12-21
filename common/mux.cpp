#include "mux.h"
#include "crc32.h"
#include <cstring>

bool MuxChannel::send(mux::Type t, uint32_t stream, const uint8_t* data, uint32_t len, std::wstring* err) {
    std::lock_guard<std::mutex> lk(wmtx_);
    std::vector<uint8_t> frame(sizeof(mux::Header) + len);
    auto* h = reinterpret_cast<mux::Header*>(frame.data());
    h->magic   = mux::kMagic;
    h->type    = (uint8_t)t;
    h->flags   = 0;
    h->version = mux::kVersion;
    h->stream  = stream;
    h->seq     = seqOut_++;
    h->len     = len;
    h->crc     = len ? crc32(data, len) : 0;
    if (len) memcpy(frame.data() + sizeof(mux::Header), data, len);
    return dev_.write(frame.data(), frame.size(), err);
}

int MuxChannel::recv(mux::Type* t, uint32_t* stream, std::vector<uint8_t>* payload,
                     ULONG timeoutMs, std::wstring* err) {
    for (;;) {
        while (acc_.size() >= sizeof(mux::Header)) {
            auto* h = reinterpret_cast<mux::Header*>(acc_.data());
            if (h->magic != mux::kMagic || h->version != mux::kVersion || h->len > mux::kMaxPayload) {
                acc_.erase(acc_.begin());
                continue;
            }
            size_t need = sizeof(mux::Header) + h->len;
            if (acc_.size() < need) break;
            uint32_t crc = h->len ? crc32(acc_.data() + sizeof(mux::Header), h->len) : 0;
            if (crc != h->crc) { acc_.erase(acc_.begin()); continue; }
            if (t)       *t = (mux::Type)h->type;
            if (stream)  *stream = h->stream;
            if (payload) payload->assign(acc_.begin() + sizeof(mux::Header), acc_.begin() + need);
            acc_.erase(acc_.begin(), acc_.begin() + need);
            return 1;
        }
        uint8_t buf[65536];
        int n = dev_.read(buf, sizeof(buf), timeoutMs, err);
        if (n < 0) return -1;
        if (n == 0) return 0;
        acc_.insert(acc_.end(), buf, buf + n);
    }
}
