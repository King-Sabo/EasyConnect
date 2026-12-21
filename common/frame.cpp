#include "frame.h"
#include "crc32.h"
#include <cstring>

bool FrameChannel::send(proto::Type t, const uint8_t* data, uint32_t len, std::wstring* err) {
    std::vector<uint8_t> frame(sizeof(proto::Header) + len);
    auto* h = reinterpret_cast<proto::Header*>(frame.data());
    h->magic   = proto::kMagic;
    h->type    = (uint8_t)t;
    h->flags   = 0;
    h->version = proto::kVersion;
    h->seq     = seqOut_++;
    h->len     = len;
    h->crc     = len ? crc32(data, len) : 0;
    if (len) memcpy(frame.data() + sizeof(proto::Header), data, len);
    return dev_.write(frame.data(), frame.size(), err);
}

int FrameChannel::recv(proto::Type* t, std::vector<uint8_t>* payload,
                       ULONG timeoutMs, std::wstring* err) {
    for (;;) {
        while (acc_.size() >= sizeof(proto::Header)) {
            auto* h = reinterpret_cast<proto::Header*>(acc_.data());
            if (h->magic != proto::kMagic || h->version != proto::kVersion ||
                h->len > proto::kMaxPayload) {
                acc_.erase(acc_.begin());
                continue;
            }
            size_t need = sizeof(proto::Header) + h->len;
            if (acc_.size() < need) break;
            uint32_t crc = h->len ? crc32(acc_.data() + sizeof(proto::Header), h->len) : 0;
            if (crc != h->crc) { acc_.erase(acc_.begin()); continue; }
            if (t) *t = (proto::Type)h->type;
            if (payload) payload->assign(acc_.begin() + sizeof(proto::Header), acc_.begin() + need);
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
