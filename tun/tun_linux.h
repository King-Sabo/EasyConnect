#pragma once
// l3 adapter for Linux: a /dev/net/tun interface, configured with ioctls. Needs
// CAP_NET_ADMIN. The interface, its address and its routes vanish on close.
#include "device.h" // lastErr
#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <net/if.h>
#include <net/route.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

class TunAdapter
{
  public:
    TunAdapter()                              = default;
    TunAdapter(const TunAdapter &)            = delete;
    TunAdapter &operator=(const TunAdapter &) = delete;
    ~TunAdapter()
    {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        if (ctl_ >= 0) {
            ::close(ctl_);
        }
    }

    bool open(std::wstring *err)
    {
        fd_ = ::open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
        if (fd_ < 0) {
            return fail(err, L"/dev/net/tun");
        }
        ifreq ifr     = req("easytun%d");
        ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
        if (ioctl(fd_, TUNSETIFF, &ifr) < 0) {
            return fail(err, L"TUNSETIFF (needs root or CAP_NET_ADMIN)");
        }
        name_ = ifr.ifr_name;
        ctl_  = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        return ctl_ >= 0 || fail(err, L"socket");
    }

    bool setIp(const std::string &ip, int prefix, std::wstring *err)
    {
        ifreq   ifr = req(name_.c_str());
        in_addr a{};
        if (inet_pton(AF_INET, ip.c_str(), &a) != 1 || prefix < 0 || prefix > 32) {
            if (err) {
                *err = L"bad --tun-ip address or --prefix";
            }
            return false;
        }
        put(ifr.ifr_addr, a);
        if (ioctl(ctl_, SIOCSIFADDR, &ifr) < 0) {
            return fail(err, L"SIOCSIFADDR");
        }
        put(ifr.ifr_netmask, mask(prefix));
        if (ioctl(ctl_, SIOCSIFNETMASK, &ifr) < 0) {
            return fail(err, L"SIOCSIFNETMASK");
        }
        ifr           = req(name_.c_str());
        ifr.ifr_flags = IFF_UP | IFF_RUNNING;
        return ioctl(ctl_, SIOCSIFFLAGS, &ifr) == 0 || fail(err, L"SIOCSIFFLAGS");
    }

    // Best-effort, like the Windows adapter.
    void setMtu(int mtu)
    {
        ifreq ifr   = req(name_.c_str());
        ifr.ifr_mtu = mtu;
        (void)ioctl(ctl_, SIOCSIFMTU, &ifr);
    }

    // Route a destination (CIDR, e.g. "192.168.1.50/32") into the tunnel.
    bool addRoute(const std::string &cidr, std::wstring *err)
    {
        size_t      slash = cidr.find('/');
        std::string ip    = cidr.substr(0, slash);
        int         plen  = slash == std::string::npos ? 32 : atoi(cidr.c_str() + slash + 1);
        in_addr     a{};
        if (inet_pton(AF_INET, ip.c_str(), &a) != 1 || plen < 0 || plen > 32) {
            if (err) {
                *err = L"bad --route address";
            }
            return false;
        }
        in_addr m  = mask(plen);
        a.s_addr  &= m.s_addr;
        rtentry rt{};
        put(rt.rt_dst, a);
        put(rt.rt_genmask, m);
        put(rt.rt_gateway, in_addr{});
        rt.rt_flags = (unsigned short)(RTF_UP | (plen == 32 ? RTF_HOST : 0));
        rt.rt_dev   = const_cast<char *>(name_.c_str());
        return ioctl(ctl_, SIOCADDRT, &rt) == 0 || errno == EEXIST || fail(err, L"SIOCADDRT");
    }

    bool start(std::wstring *)
    {
        return true;
    }

    std::wstring name() const
    {
        return utf8tow(name_);
    }

    // One packet the OS routed into the tunnel. 1 = packet, 0 = timeout, -1 = error.
    int recvPacket(std::vector<uint8_t> &pkt, uint32_t timeoutMs)
    {
        pkt.resize(65536);
        for (int attempt = 0; attempt < 2; ++attempt) {
            ssize_t n = ::read(fd_, pkt.data(), pkt.size());
            if (n > 0) {
                pkt.resize((size_t)n);
                return 1;
            }
            if (n < 0 && errno != EAGAIN && errno != EINTR) {
                return -1;
            }
            pollfd p{fd_, POLLIN, 0};
            if (attempt == 0 && ::poll(&p, 1, (int)timeoutMs) <= 0) {
                return 0;
            }
        }
        return 0;
    }

    // Inject one packet into the stack. Packets the kernel rejects are dropped.
    void sendPacket(const uint8_t *p, size_t n)
    {
        ssize_t w = ::write(fd_, p, n);
        (void)w;
    }

  private:
    static ifreq req(const char *name)
    {
        ifreq ifr{};
        strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
        return ifr;
    }
    static void put(sockaddr &sa, in_addr a)
    {
        sockaddr_in in{};
        in.sin_family = AF_INET;
        in.sin_addr   = a;
        static_assert(sizeof(in) == sizeof(sa), "sockaddr_in fits sockaddr");
        memcpy(&sa, &in, sizeof(in));
    }
    static in_addr mask(int prefix)
    {
        in_addr m{};
        m.s_addr = prefix ? htonl(0xFFFFFFFFu << (32 - prefix)) : 0;
        return m;
    }
    static bool fail(std::wstring *err, const wchar_t *what)
    {
        if (err) {
            *err = std::wstring(what) + L": " + lastErr();
        }
        return false;
    }

    int         fd_  = -1;
    int         ctl_ = -1;
    std::string name_;
};
