#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winusb.h>
#endif
#include <string>
#include <vector>
#include <cstdint>
#include <cstddef>

struct DeviceInfo {
    std::wstring path; // Windows: device interface path. Linux: sysfs name, e.g. "3-1.2"
    uint16_t     vid = 0;
    uint16_t     pid = 0;
    std::wstring desc;
};

struct libusb_context;
struct libusb_device_handle;

// Host-to-host bridge cable: first bulk IN/OUT pipe pair as a raw byte transport.
// Backends: device.cpp (WinUSB) and device_linux.cpp (libusb).
// Single reader thread uses read(); writes are serialized by the caller. One
// read() and one write() may run concurrently.
class UsbDevice
{
  public:
    UsbDevice() = default;
    ~UsbDevice();
    UsbDevice(const UsbDevice &)            = delete;
    UsbDevice &operator=(const UsbDevice &) = delete;

    static std::vector<DeviceInfo> list(uint16_t vid = 0);

    bool open(const std::wstring &path, std::wstring *err);
    bool openByVidPid(uint16_t vid, const std::vector<uint16_t> &pids, std::wstring *chosenPath, std::wstring *err);
    void close();
    bool valid() const;

    // Writes all of data, or fails. Ends the transfer with a short packet.
    bool write(const uint8_t *data, size_t len, std::wstring *err);
    // >0 = bytes read, 0 = timeout, -1 = error.
    int read(uint8_t *buf, size_t cap, uint32_t timeoutMs, std::wstring *err);

  private:
#ifdef _WIN32
    bool                    initPipes(std::wstring *err);
    HANDLE                  h_       = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE wu_      = nullptr;
    UCHAR                   epIn_    = 0;
    UCHAR                   epOut_   = 0;
    USHORT                  inMax_   = 512;
    USHORT                  outMax_  = 512;
    HANDLE                  hEvtIn_  = nullptr;
    HANDLE                  hEvtOut_ = nullptr;
#else
    libusb_context       *ctx_    = nullptr;
    libusb_device_handle *dev_    = nullptr;
    int                   iface_  = -1;
    uint8_t               epIn_   = 0;
    uint8_t               epOut_  = 0;
    int                   outMax_ = 512;
#endif
};

std::string  wtoutf8(const std::wstring &w);
std::wstring utf8tow(const std::string &s);
#ifdef _WIN32
std::wstring lastErr(DWORD e = GetLastError());
#else
std::wstring lastErr(int e); // errno value
std::wstring lastErr();      // current errno
#endif
