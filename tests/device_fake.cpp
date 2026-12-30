// UsbDevice backend for the tests: one end of the "cable" is a Unix socket and
// the device path is its file name. e2e.py plays the cable; test_framing uses the
// name "pair", where the first one to open it listens and the second one connects. Linked instead of
// device_linux.cpp, never shipped.
#include "device.h"
#include "trace.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// The socket is kept in iface_; there is no libusb handle.
static std::string g_path;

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
        iface_ = s;
        g_path = name;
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
        trace::bytes("in", buf, (size_t)n);
        return (int)n;
    }
    if (err) {
        *err = L"fake cable unplugged";
    }
    return -1;
}

bool UsbDevice::write(const uint8_t *data, size_t len, std::wstring *err, uint32_t timeoutMs)
{
    trace::bytes("out", data, len);
    // stands for the 15 s write timeout of the real backends
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min<uint32_t>(timeoutMs, 2000));
    while (len > 0) {
        pollfd p{iface_, POLLOUT, 0};
        bool   full = poll(&p, 1, 20) == 0;
        if (!full && access((g_path + ".blocked").c_str(), F_OK) == 0) { // see Cable in e2e.py
            full = true;
            usleep(20000);
        }
        if (full && !noWrites_ && std::chrono::steady_clock::now() < end) {
            continue;
        }
        errno     = EAGAIN;
        ssize_t n = full || noWrites_ ? -1 : send(iface_, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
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
