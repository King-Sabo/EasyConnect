#pragma once
#include "crc32.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// What arrived but is not for us; tells why there is no connection.
struct Stranger {
    uint32_t magic   = 0; // of an EasyConnect tool, 0 = none seen
    uint16_t version = 0;

    bool operator!=(const Stranger &o) const
    {
        return magic != o.magic || version != o.version;
    }
    std::wstring explain(uint32_t ourMagic, uint16_t ourVersion) const
    {
        if (magic != ourMagic) {
            return magic == 0x55424C43 ? L"the other end runs EasyShell (EasyServer/EasyClient), not EasyTun"
                                       : L"the other end runs EasyTun, not EasyShell (EasyServer/EasyClient)";
        }
        return L"the other end speaks protocol version " + std::to_wstring(version) + L", this one version " +
               std::to_wstring(ourVersion) + L": use the same EasyConnect release on both machines";
    }
};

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
            note(off++);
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

    const Stranger &stranger() const
    {
        return stranger_;
    }

  private:
    // Magic and version are at the same place in both protocols.
    void note(size_t off)
    {
        uint32_t m;
        uint16_t v;
        memcpy(&m, acc_.data() + off, sizeof(m));
        memcpy(&v, acc_.data() + off + 6, sizeof(v));
        if ((m == 0x55424C43 || m == 0x4E555443) && (m != magic_ || v != version_)) {
            stranger_.magic   = m;
            stranger_.version = v;
        }
    }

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
    Stranger             stranger_;
};
