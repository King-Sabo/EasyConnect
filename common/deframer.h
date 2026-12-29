#pragma once
#include "crc32.h"
#include <cstdint>
#include <cstring>
#include <vector>

// Cuts frames out of the received byte stream; shared by both protocols. Finds
// the next frame by magic, version and CRC (see protocol.md, section 2).
template <typename Header> class Deframer
{
  public:
    Deframer(uint32_t magic, uint16_t version, uint32_t maxPayload)
            : magic_(magic),
              version_(version),
              maxPayload_(maxPayload)
    {
    }

    void append(const uint8_t *p, size_t n)
    {
        acc_.insert(acc_.end(), p, p + n);
    }
    void clear()
    {
        acc_.clear();
    }

    // Takes the next complete frame out of the buffer.
    bool next(Header *h, std::vector<uint8_t> *payload)
    {
        size_t off = 0;
        Probe  p;
        while ((p = probe(off)) == Probe::No) {
            ++off;
        }
        bool   ok  = p == Probe::Complete;
        size_t end = off;
        if (ok) {
            memcpy(h, acc_.data() + off, sizeof(Header));
            end += sizeof(Header) + h->len;
            if (payload) {
                payload->assign(acc_.begin() + off + sizeof(Header), acc_.begin() + end);
            }
        }
        acc_.erase(acc_.begin(), acc_.begin() + end);
        return ok;
    }

    // Call when nothing has arrived for a while. A sender that died in the middle
    // of a frame leaves a header whose payload never comes, and the frames of the
    // next sender would be taken for that payload. If a complete frame follows,
    // drop everything in front of it.
    bool skipTruncated()
    {
        for (size_t off = 1; off + sizeof(Header) <= acc_.size(); ++off) {
            if (probe(off) == Probe::Complete) {
                acc_.erase(acc_.begin(), acc_.begin() + off);
                return true;
            }
        }
        return false;
    }

  private:
    enum class Probe {
        No,
        NeedMore,
        Complete
    };
    Probe probe(size_t off) const
    {
        if (acc_.size() - off < sizeof(Header)) {
            return Probe::NeedMore;
        }
        Header h;
        memcpy(&h, acc_.data() + off, sizeof(h));
        if (h.magic != magic_ || h.version != version_ || h.len > maxPayload_) {
            return Probe::No;
        }
        if (acc_.size() - off - sizeof(Header) < h.len) {
            return Probe::NeedMore;
        }
        uint32_t crc = h.len ? crc32(acc_.data() + off + sizeof(Header), h.len) : 0;
        return crc == h.crc ? Probe::Complete : Probe::No;
    }

    const uint32_t       magic_;
    const uint16_t       version_;
    const uint32_t       maxPayload_;
    std::vector<uint8_t> acc_;
};
