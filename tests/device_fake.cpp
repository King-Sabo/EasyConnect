// UsbDevice backend for the tests: one end of the "cable" is a Unix socket and
// the device path is its file name. e2e.py plays the cable; test_framing uses the
// name "pair", where the first one to open it listens and the second one connects. Linked instead of
// device_linux.cpp, never shipped.
#include "device.h"
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

// The socket is kept in iface_; there is no libusb handle.

std::vector<DeviceInfo> UsbDevice::list(uint16_t)
{
    return {};
}

UsbDevice::~UsbDevice()
{
    close();
}

bool UsbDevice::valid() const
{
    return iface_ >= 0;
}

void UsbDevice::close()
{
    if (iface_ >= 0) {
        ::close(iface_);
        iface_ = -1;
    }
}

bool UsbDevice::open(const std::wstring &path, std::wstring *err)
{
    std::string name = wtoutf8(path);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, name.c_str(), sizeof(a.sun_path) - 1);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(s, (sockaddr *)&a, sizeof(a)) == 0) {
        timeval tv{2, 0}; // stands for the 15 s write timeout of the real backends
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        iface_ = s;
        return true;
    }
    int one = -1;
    if (name.size() > 5 && name.compare(name.size() - 5, 5, "/pair") == 0 && bind(s, (sockaddr *)&a, sizeof(a)) == 0 &&
        listen(s, 1) == 0) {
        one = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
        unlink(name.c_str());
    }
    if (one < 0 && err) {
        *err = L"fake cable: " + lastErr();
    }
    ::close(s);
    iface_ = one;
    return one >= 0;
}

bool UsbDevice::openByVidPid(uint16_t, const std::vector<uint16_t> &, std::wstring *, std::wstring *err)
{
    if (err) {
        *err = L"fake cable: use --path <socket>";
    }
    return false;
}

int UsbDevice::read(uint8_t *buf, size_t cap, uint32_t timeoutMs, std::wstring *err)
{
    pollfd p{iface_, POLLIN, 0};
    if (poll(&p, 1, (int)timeoutMs) <= 0) {
        return 0;
    }
    ssize_t n = recv(iface_, buf, cap, 0);
    if (n > 0) {
        return (int)n;
    }
    if (err) {
        *err = L"fake cable unplugged";
    }
    return -1;
}

bool UsbDevice::write(const uint8_t *data, size_t len, std::wstring *err)
{
    while (len > 0) {
        ssize_t n = send(iface_, data, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            if (err) {
                *err = L"fake cable: " + lastErr();
            }
            return false;
        }
        data += n;
        len  -= (size_t)n;
    }
    return true;
}
